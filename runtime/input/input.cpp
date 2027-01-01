// Input layer (see input.h). Wii Remote core button bits (WiiBrew "Wiimote", core buttons):
// 0x0100 left, 0x0200 right, 0x0400 down, 0x0800 up, 0x1000 plus, 0x0001 two, 0x0002 one,
// 0x0004 B, 0x0008 A, 0x0010 minus, 0x0080 home.
//
// WRC_PAD_SCRIPT: comma-separated items, times in seconds since input start:
//   "T:btn" press for 0.15 s, "T1-T2:btn" hold, "T1-T2:sx=-1" / "sy=1" nunchuk stick (-1..1),
//   "T1-T2:px=0.3" / "py=0.6" pointer (0..1), "T1-T2:shake" / "ncshake" motion,
//   "T1-T2:mx=4" / "my=-2" mouse motion in counts per 10 ms poll (direct aim tests),
//   "T1-T2:rx=0.5" / "ry=1" the controller's right stick as read (-1..1, up and right positive; direct aim, headless),
//   Buttons: a b 1 2 plus minus home up down left right c z, e (the E key: A at a use prompt, else minus).
//   "T:key=1" / "T:pad=LT": a key or controller button by its name in bindings.h, through the bindings in force.
#include "input/input.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "cpu/guest.h"
#include "gpu/prompts.h"
#include "input/bindings.h"
#include "input/controls_overlay.h"
#include "input/pads.h"
#include "os/corpses.h"
#include "os/frame_rate.h"
#include "os/guest_call.h"
#include "os/quit_menu.h"
#include "os/title_symbols.h"

namespace wrc::input {
void direct_aim_frontend();  // below
void use_prompt_frontend();   // below
namespace {
constexpr uint16_t kLeft = 0x0100, kRight = 0x0200, kDown = 0x0400, kUp = 0x0800, kPlus = 0x1000, kTwo = 0x0001,
                   kOne = 0x0002, kB = 0x0004, kA = 0x0008, kMinus = 0x0010, kHome = 0x0080;

enum Virtual : uint32_t {  // virtual inputs beyond the core buttons
  kVC = 1u << 16, kVZ = 1u << 17, kVShake = 1u << 18, kVNcShake = 1u << 19,
  kVUse = 1u << 20,  // E: A while a use prompt is up, else Minus (resolved in input_poll)
};

struct ScriptItem {
  double t0, t1;
  uint32_t buttons = 0;  // core | virtual bits
  int axis = -1;         // 0 sx, 1 sy, 2 px, 3 py, 4 mx, 5 my, 6 rx, 7 ry
  float value = 0;
  uint32_t key = 0, pad = 0;  // an input of bindings.h
};

bool g_devices = false;
std::vector<ScriptItem> g_script;
std::chrono::steady_clock::time_point g_t0;
std::atomic<uint64_t> g_keys[4];  // 256 virtual-key states
std::atomic<uint32_t> g_mouse_buttons{0};
std::atomic<bool> g_focused{false}, g_mouse_inside{false};
std::mutex g_mouse_mutex;
float g_mouse_x = 0.5f, g_mouse_y = 0.5f;
float g_ptr_x = 0.5f, g_ptr_y = 0.5f;  // the pointer (screen 0..1), mouse and right stick
bool g_mouse_moved = false;  // under g_mouse_mutex: a WM_MOUSEMOVE since the last poll
uint64_t g_ticks = 0;
// Mouse look
bool g_mouselook = false;
float g_look_sens = 1.0f;
std::atomic<bool> g_captured{false};  // the window has the mouse captured
std::atomic<bool> g_gameplay{false};  // menu (false) or gameplay (true) bindings
std::atomic<int> g_cap_req{0};        // for the window thread: 1 capture, -1 release
std::atomic<bool> g_manual_release{false};  // F2 released the mouse during gameplay
// Gameplay = the player strat reads the pointer (strat native ass_WiiGetPointerPos, once per game
// frame while it is in control) or the level word is set, and the pause menu is not up.
// GameLevelLoaded alone is 0 during all of 04_01's gameplay (run mode0401), so in 04_01 the
// bindings stayed in menu mode and direct aim never engaged (seen live, 2026-11-14).
uint64_t g_ptr_read_tick = 0;      // g_ticks when the pointer native last ran for a controller
bool g_ptr_read_ever = false;
uint64_t g_unpaused_idle = 0;      // polls, unpaused, without a pointer read for over 1 s
bool game_wants_play() {
  const uint8_t* lv = host(sym::GameLevelLoaded);
  const bool level = (lv[0] | lv[1] | lv[2] | lv[3]) != 0;
  const bool paused = *host(sym::GamePausedFlag) != 0;
  // A pointer read keeps gameplay for 1 s: loading hitches and streaming must not flip the mode.
  const bool reading = g_ptr_read_ever && g_ticks - g_ptr_read_tick <= 100;
  // Front-end, level end, death or a long cutscene (3 s unpaused without the player reading):
  // the next player starts with a level view and no use prompt.
  g_unpaused_idle = (reading || paused) ? 0 : g_unpaused_idle + 1;
  if (g_unpaused_idle == 300) {
    direct_aim_frontend();
    use_prompt_frontend();
  }
  return (level || reading) && !paused;
}
void set_mode(bool gameplay) {
  if (gameplay != g_gameplay.load())
    log_write(LogLevel::Info, "input: %s mode", gameplay ? "gameplay" : "menu");
  g_gameplay = gameplay;
  g_manual_release = false;
  if (g_mouselook) g_cap_req = gameplay ? 1 : -1;
}
std::atomic<int> g_dx{0}, g_dy{0};
float g_vx = 0, g_vy = 0;  // filtered mouse speed, counts per 10 ms poll
float g_aim_dz = 0.03f;    // WRC_AIM_DEADZONE: pointer offset where the game starts turning

// Direct aim (default on with devices since a live run 2026-11-11; WRC_DIRECT_AIM=0 off,
// =1 also headless): mouse counts turn the player strat's angles in the strat native
// ass_WiiGetPointerPos (hle::ass_WiiGetPointerPos below), the pointer stays at the centre.
// Guest thread only: input_poll and the native both run on it.
bool g_direct_aim = false;
float g_aim_deg_per_count = 0.04f;  // x WRC_MOUSE_SENS
float g_aim_cx = 0, g_aim_cy = 0;   // counts not yet applied
float g_script_mx = 0, g_script_my = 0;  // pad script mx / my: counts per 10 ms, as a steady rate
// Right stick in direct aim: degrees per second, applied with each frame's real duration. The mouse
// counts are taken straight from the window's raw input at frame time (direct_aim_apply): taking
// them in the 100 Hz poll gave a 60 fps frame one or two polls' worth (10 or 20 ms) of motion, so
// the turn speed alternated from frame to frame and the weapon's sway trembled (seen in a recording,
// 2026-11-14).
float g_aim_stick_x = 0, g_aim_stick_y = 0;
float g_stick_speed = 80.0f;   // WRC_STICK_SPEED: degrees per second sideways at full tilt; 0.6 of it up and down
bool g_stick_invert = false;   // WRC_STICK_INVERT=1: stick up looks down
bool g_stick_smooth = false;   // WRC_STICK_CURVE=1: slow near the centre, see stick_turn
// The raw right stick (-1..1, up positive) -> g_aim_stick_*. Even: proportional, each axis from its dead zone on, so it
// starts at a quarter of the speed. Smooth: a round dead zone, then from 0 with the square of the tilt, same direction.
void stick_turn(float rx, float ry) {
  constexpr float kDead = 0.265f;  // XInput's recommended dead zone
  float x = std::fabs(rx) < kDead ? 0.0f : rx, y = std::fabs(ry) < kDead ? 0.0f : ry;
  if (g_stick_smooth) {
    const float m = std::sqrt(rx * rx + ry * ry), t = std::clamp((m - kDead) / (1.0f - kDead), 0.0f, 1.0f);
    const float k = m > 0 ? t * t / m : 0.0f;
    x = rx * k, y = ry * k;
  }
  g_aim_stick_x = x * g_stick_speed;
  g_aim_stick_y = y * g_stick_speed * (g_stick_invert ? 0.6f : -0.6f);  // positive looks down, as the mouse does
}
uint64_t g_aim_tick = 0;            // g_ticks when the native last took them

std::atomic<int> g_last_device{kDeviceKeyboard};
void used(int device) {
  static const char* const name[kDevices] = {"keyboard / mouse", "Xbox controller", "PlayStation controller"};
  if (g_last_device.exchange(device) != device) log_write(LogLevel::Info, "input: last device now the %s", name[device]);
}

uint32_t button_bits(const std::string& n) {
  static const struct {
    const char* name;
    uint32_t bits;
  } t[] = {{"a", kA}, {"b", kB}, {"1", kOne}, {"2", kTwo}, {"plus", kPlus}, {"minus", kMinus}, {"home", kHome},
           {"up", kUp}, {"down", kDown}, {"left", kLeft}, {"right", kRight}, {"c", kVC}, {"z", kVZ},
           {"shake", kVShake}, {"ncshake", kVNcShake}, {"e", kVUse}};
  for (auto& e : t)
    if (n == e.name) return e.bits;
  return 0;
}

void parse_script(const char* s) {
  std::string all(s);
  size_t pos = 0;
  while (pos < all.size()) {
    size_t end = all.find(',', pos);
    std::string item = all.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    pos = end == std::string::npos ? all.size() : end + 1;
    size_t colon = item.find(':');
    if (colon == std::string::npos) continue;
    std::string tm = item.substr(0, colon), what = item.substr(colon + 1);
    ScriptItem it;
    size_t dash = tm.find('-');
    it.t0 = std::atof(tm.c_str());
    it.t1 = dash == std::string::npos ? it.t0 + 0.15 : std::atof(tm.c_str() + dash + 1);
    size_t eq = what.find('=');
    if (eq != std::string::npos) {
      std::string ax = what.substr(0, eq);
      if (ax == "key") it.key = key_code(what.substr(eq + 1));
      if (ax == "pad") it.pad = pad_code(what.substr(eq + 1));
      it.axis = ax == "sx" ? 0 : ax == "sy" ? 1 : ax == "px" ? 2 : ax == "py" ? 3 : ax == "mx" ? 4 : ax == "my" ? 5 : ax == "rx" ? 6 : ax == "ry" ? 7 : -1;
      it.value = float(std::atof(what.c_str() + eq + 1));
    } else {
      it.buttons = button_bits(what);
    }
    if (!it.buttons && it.axis < 0 && !it.key && !it.pad) {
      log_write(LogLevel::Warn, "input: pad script item '%s' not understood", item.c_str());
      continue;
    }
    g_script.push_back(it);
  }
  log_write(LogLevel::Info, "input: pad script with %zu items", g_script.size());
}

// Where the game draws its cursor for a remote pointing at p (0..1), measured on the name keyboard
// (run ptr2, 640 x 448 picture): x = 210 + (p - 0.5) * 1450, y = 191 + (p - 0.5) * 775 px
// (KPAD's pointer gain and the sensor-bar offset as the game uses them). to_remote() inverts it,
// so a screen position (0..1 of the picture, from the mouse or a script) lands the cursor there.
struct PointerCal {
  float cx = 210.0f / 640.0f, cy = 191.0f / 448.0f;  // cursor for p = 0.5, as a fraction of the picture
  float gx = 1450.0f / 640.0f, gy = 775.0f / 448.0f;  // picture widths per unit of p
};
const PointerCal kCal;
float to_remote_x(float screen) { return 0.5f + (screen - kCal.cx) / kCal.gx; }
float to_remote_y(float screen) { return 0.5f + (screen - kCal.cy) / kCal.gy; }

bool key(uint32_t vk) { return (g_keys[(vk >> 6) & 3].load() >> (vk & 63)) & 1; }

// An input of the bindings table (bindings.h): a key or a mouse button; a controller button.
bool key_down(uint32_t code) {
  if (!code) return false;
  return code >= kMouseBase ? (g_mouse_buttons.load() >> (code - kMouseBase)) & 1 : key(code);
}
bool bound_key(uint32_t code) {
  for (int a = 0; a < kActions; ++a)
    if (binding(a).key[0] == code || binding(a).key[1] == code) return true;
  return false;
}

// The meaning of an input that pauses in gameplay and goes back in menus is fixed when it goes down: pausing
// flips the mode while Esc is still held, and Esc must not then turn into Back (which resumes).
struct Latch {
  bool was = false, play = false;
  bool update(bool down, bool now) {
    if (down && !was) play = now;
    was = down;
    return play;
  }
};

// Keys, mouse buttons and controller buttons -> the remote's buttons (core | virtual bits) and the stick, for the
// mode in force. Down(code) says whether a key is down. No other state than the latches: --selftest menus calls it.
struct MapState {
  Latch esc, back, pause_key[2], pause_pad[2];
};
template <class Down>
uint32_t map_inputs(MapState& st, Down kd, uint32_t pw, bool play, float mv[2]) {
  uint32_t b = 0;
  const bool esc_play = st.esc.update(kd(VK_ESCAPE), play), back_play = st.back.update((pw & kPadB) != 0, play);
  const Binding& pause = binding(kActPause);
  for (int i = 0; i < 2; ++i) {
    const bool k = kd(pause.key[i]), p = (pw & pause.pad[i]) != 0;
    const bool kp = st.pause_key[i].update(k, play), pp = st.pause_pad[i].update(p, play);
    // Start (or another key than the menus' own) also leaves the pause menu, as Wii 2 does.
    if (k && (kp || !menu_own_key(pause.key[i]))) b |= kTwo;
    if (p && (pp || !menu_own_pad(pause.pad[i]))) b |= kTwo;
  }
  auto held = [&](int a) {
    const Binding& d = binding(a);
    for (int i = 0; i < 2; ++i) {
      // Esc and pad B count for an action only when they went down in gameplay, and then until they go up.
      if (kd(d.key[i]) && (d.key[i] == VK_ESCAPE ? esc_play : play)) return true;
      if ((pw & d.pad[i]) && (d.pad[i] == kPadB ? back_play : play)) return true;
      if (!play && (kd(menu_binding(a).key[i]) || (pw & menu_binding(a).pad[i]))) return true;
    }
    return false;
  };
  if (play) {
    if (held(kActShoot)) b |= kB;
    if (held(kActJump)) b |= kA;
    if (held(kActZoom)) b |= kDown;
    if (held(kActSpin)) b |= kUp;
    if (held(kActNextWeapon)) b |= kRight;
    if (held(kActNextGrenade)) b |= kLeft;
  } else {  // point and confirm, right button back
    if (kd(kMouseBase) || kd(VK_RETURN) || kd(VK_SPACE) || (pw & kPadA)) b |= kA;
    if (kd(kMouseBase + 1)) b |= kB;
    if (kd(VK_BACK) || (pw & kPadX)) b |= kMinus;
    if (pw & kPadUp) b |= kUp;
    if (pw & kPadRight) b |= kRight;
    if (pw & kPadDown) b |= kDown;
    if (pw & kPadLeft) b |= kLeft;
    // 1-4 are the D-pad beside the arrow keys, unless an action's button is on them (1: target lock, Z).
    static constexpr uint32_t kDigit[4] = {kUp, kRight, kDown, kLeft};
    for (uint32_t i = 0; i < 4; ++i)
      if (kd('1' + i) && !menu_action_key('1' + i)) b |= kDigit[i];
  }
  if (kd(VK_ESCAPE) && !esc_play) b |= kB;
  if ((pw & kPadB) && !back_play) b |= kB;
  // The arrow keys are the D-pad everywhere unless an action has them.
  static const struct {
    uint32_t vk, bit;
  } kArrow[] = {{VK_UP, kUp}, {VK_RIGHT, kRight}, {VK_DOWN, kDown}, {VK_LEFT, kLeft}};
  for (const auto& ar : kArrow)
    if (kd(ar.vk) && (!play || !bound_key(ar.vk))) b |= ar.bit;
  if (held(kActLock)) b |= kVZ;
  if (held(kActCrouch)) b |= kVC;
  if (held(kActAse)) b |= kPlus;
  if (held(kActScore)) b |= kOne;
  if (!play && held(kActPause)) b |= kTwo;
  if (held(kActReload)) b |= kMinus;
  if (held(kActUse)) b |= kVUse;  // A at a use prompt, else Minus (resolved in input_poll)
  if (held(kActMelee)) b |= kVShake;
  if (held(kActGrenade)) b |= kVNcShake;
  if (held(kActForward)) mv[1] += 1;
  if (held(kActBackward)) mv[1] -= 1;
  if (held(kActLeft)) mv[0] -= 1;
  if (held(kActRight)) mv[0] += 1;
  return b;
}

uint8_t stick_byte(float v) {  // -1..1 -> nunchuk stick byte (centre 0x80, range about +-0x60)
  v = std::fmax(-1.0f, std::fmin(1.0f, v));
  return uint8_t(std::lround(128.0f + v * 100.0f));
}

void shake(uint16_t a[3], uint64_t t, uint16_t rest_z) {  // +-2 g on X / Y at 5 Hz
  float s = std::sin(float(t) * 0.0314159f * 10.0f);
  a[0] = uint16_t(0x200 + int(s * 0x130));
  a[1] = uint16_t(0x200 + int(s * 0x130));
  a[2] = rest_z;
}
}  // namespace

// ---- Use prompts (2026-11-11: E opens ammo crates). The game's Wii prompts "<JUMP> to get
// Human ammunition" (gametext Platform-Wii-53) and "<JUMP> to interact" (Platform-Wii-52) are
// answered with A, which is also jump. Player and crate scripts read the buttons inside the strat
// VM, so the input layer cannot tell a crate press from a jump; the HUD can: the HUD strat shows
// the prompt with the strat native ass_FlashMovieCallY(movie, "vShowInstructionText", <gametext
// entry>) and hides it with ass_FlashMovieCall(movie, "vHideInstructionText") (native table
// 0x8055ECD8 / 0x8055EBE0; found with WRC_NATIVE_TRACE, live run ekey-live at a crate in
// 03_01). Both natives are wrapped (bytes checked first): a use prompt is up from its Show until
// the next Hide or another instruction text. E presses A while one is up, else Minus.
namespace {
std::atomic<bool> g_use_prompt{false};
GuestFn g_orig_call_y = nullptr, g_orig_call = nullptr;
bool guest_ptr(uint32_t ea) {
  return (ea >= 0x80000000u && ea < 0x81800000u - 64) || (ea >= 0x90000000u && ea < 0x94000000u - 64);
}
// The function a Flash call names: bare ("vShowInstructionText") or with its movie clip
// ("_level0.HUD_Common.vShowInstructionText").
bool flash_function_is(uint32_t ea, const char* name) {
  if (!guest_ptr(ea)) return false;
  const char* s = reinterpret_cast<const char*>(host(ea));
  const size_t n = strnlen(s, 128), k = std::strlen(name);
  return n < 128 && n >= k && std::strcmp(s + n - k, name) == 0 && (n == k || s[n - k - 1] == '.');
}
// A game text's id ("Platform-Wii-53"): the entry is a table of (pointer, 0) pairs: id, English, French,
// German, Spanish, Italian. Older code here took the entry for the id itself, so no prompt was ever seen
// and E never opened a crate (found 2026-12-25 in a memory dump of 03_01).
const char* text_id(CPU& c, uint32_t entry) {
  if (!guest_ptr(entry) || (entry & 3)) return "";
  const uint32_t id = rd32(c, entry);
  if (!guest_ptr(id)) return "";
  const char* s = reinterpret_cast<const char*>(host(id));
  return strnlen(s, 64) < 64 ? s : "";
}

// Dev: WRC_DEV_INSTRUCTION=<text id>:<seconds>[,...]: at those times shows a game text as the HUD's instruction
// line, as a crate does (to see its button pictures in a headless run).
uint32_t g_hud_strat = 0, g_hud_movie = 0;  // of the last ass_FlashMovieCall: the HUD's in gameplay
void dev_instruction(CPU& c) {
  static std::vector<std::pair<std::string, double>> list = [] {
    std::vector<std::pair<std::string, double>> l;
    const char* e = std::getenv("WRC_DEV_INSTRUCTION");
    std::string all = e ? e : "";
    for (size_t p = 0; p < all.size();) {
      const size_t n = std::min(all.find(',', p), all.size()), k = all.find(':', p);
      if (k < n) l.emplace_back(all.substr(p, k - p), std::atof(all.c_str() + k + 1));
      p = n + 1;
    }
    return l;
  }();
  if (list.empty() || !g_gameplay.load() || !g_hud_strat ||
      std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count() < list.front().second) return;
  const std::string id = list.front().first;
  list.erase(list.begin());
  auto find = [](const void* what, size_t n, uint32_t from, uint32_t align) -> uint32_t {
    const uint8_t* b = host(0x90000000u);
    for (uint32_t o = from; o + n < 0x04000000u; o += align)
      if (b[o] == *static_cast<const uint8_t*>(what) && !std::memcmp(b + o, what, n)) return 0x90000000u + o;
    return 0;
  };
  const uint32_t name = find("vShowInstructionText", 21, 0, 1);
  uint32_t entry = 0;
  for (uint32_t s = 0; !entry;) {
    s = find(id.c_str(), id.size() + 1, s ? s - 0x90000000u + 1 : 0, 1);
    if (!s) break;
    const uint8_t be[8] = {uint8_t(s >> 24), uint8_t(s >> 16), uint8_t(s >> 8), uint8_t(s), 0, 0, 0, 0};
    entry = find(be, 8, 0, 4);
  }
  if (!name || !entry) {
    log_write(LogLevel::Warn, "input: dev instruction %s: not found in this level (function %08X, text %08X)", id.c_str(), name, entry);
    return;
  }
  const CPU save = c;
  const uint32_t args = (c.r[1] - 0x80) & ~31u;
  for (uint32_t i = 0; i < 16; ++i) wr32(c, args + 4 * i, i ? 0 : g_hud_movie);
  wr32(c, args + 4, name);
  wr32(c, args + 8, entry);
  c.r[1] = args - 0x20;
  log_write(LogLevel::Info, "input: dev instruction %s shown (text entry %08X)", id.c_str(), entry);
  call_guest(c, sym::AssFlashMovieCallY, {g_hud_strat, args, args});
  c = save;
}

// Args block at r4: movie, function name, (Y: game text entry).
void hud_call_y(CPU& c) {
  const uint32_t a = c.r[4];
  if (flash_function_is(rd32(c, a + 4), "vShowInstructionText")) {
    const char* id = text_id(c, rd32(c, a + 8));
    const bool prompt = !std::strcmp(id, "Platform-Wii-53") || !std::strcmp(id, "Platform-Wii-52");
    if (prompt != g_use_prompt.load())
      log_write(LogLevel::Info, prompt ? "input: use prompt %s up: E = A" : "input: instruction %s replaces the use prompt", id);
    g_use_prompt = prompt;
  }
  g_orig_call_y(c);
}
void hud_call(CPU& c) {
  g_hud_strat = c.r[3];
  g_hud_movie = rd32(c, c.r[4]);
  if (flash_function_is(rd32(c, c.r[4] + 4), "vHideInstructionText") && g_use_prompt.exchange(false))
    log_write(LogLevel::Info, "input: use prompt hidden: E = Minus");
  g_orig_call(c);
}
}  // namespace
void use_prompt_frontend() { g_use_prompt = false; }  // back in the front-end: no HUD, no prompt
namespace {
void use_prompt_init() {
  CPU& c = *new CPU{};  // reads only
  static const uint32_t y[] = {0x3CA08053, 0x38A50388, 0x38A50165, 0x48000004, 0x80C40000, 0x3C608063};
  static const uint32_t n[] = {0x80A40000, 0x3C608063, 0x3863E0C8};
  bool ok = true;
  for (size_t i = 0; i < std::size(y); ++i) ok &= rd32(c, sym::AssFlashMovieCallY + 4 * uint32_t(i)) == y[i];
  for (size_t i = 0; i < std::size(n); ++i) ok &= rd32(c, sym::AssFlashMovieCall + 4 * uint32_t(i)) == n[i];
  ok &= rd32(c, sym::NativeFlashMovieCallY + 4) == sym::AssFlashMovieCallY &&
        rd32(c, sym::NativeFlashMovieCall + 4) == sym::AssFlashMovieCall;
  g_orig_call_y = generated_function(sym::AssFlashMovieCallY);
  g_orig_call = generated_function(sym::AssFlashMovieCall);
  delete &c;
  if (!ok || !g_orig_call_y || !g_orig_call) {
    log_write(LogLevel::Error, "input: HUD instruction text natives differ: E stays Minus near use prompts");
    return;
  }
  register_native(sym::AssFlashMovieCallY, hud_call_y);
  register_native(sym::AssFlashMovieCall, hud_call);
}

// ---- dev: WRC_NATIVE_TRACE=1 wraps every strat native (native table scanned at start) and logs
// each (native, strat) pair the first time it is called in gameplay and again after 1 s without
// calls; calls of the Flash (Scaleform HUD) natives are logged whenever their args change, with
// the strings they point to. How the direct aim and use prompt natives were found.
constexpr int kMaxNat = 2400;
struct NatInfo {
  GuestFn orig = nullptr;
  std::string name;
};
NatInfo g_nat[kMaxNat];
std::unordered_map<uint64_t, uint64_t> g_nat_seen;  // (index << 32 | strat) -> last tick
std::string nat_arg(CPU& c, uint32_t w) {  // a word, plus the string it (or the word it points to) points to
  char b[16];
  std::snprintf(b, sizeof b, "%08X", w);
  std::string s = b;
  for (uint32_t p : {w, (w >= 0x80000000u && w < 0x93FFFF00u && !(w & 3)) ? rd32(c, w) : 0u}) {
    if (p < 0x80000000u || p >= 0x93FFFF00u || (p >= 0x81800000u && p < 0x90000000u)) continue;
    const char* t = reinterpret_cast<const char*>(host(p));
    int n = 0;
    while (n < 60 && t[n] >= 0x20 && t[n] < 0x7F) ++n;
    if (n >= 3 && (t[n] == 0 || n == 60)) {
      s += "\"" + std::string(t, size_t(n)) + "\"";
      break;
    }
  }
  return s;
}
template <int I>
void nat_wrap(CPU& c) {
  static const bool menus = [] { const char* e = std::getenv("WRC_NATIVE_TRACE"); return e && *e == '3'; }();  // 3: in menus too
  if (menus || g_gameplay.load()) {
    const uint32_t a = c.r[5];  // the args block (r4 points to it too for natives without a result)
    if (std::strstr(g_nat[I].name.c_str(), "Flash")) {
      static std::unordered_map<uint64_t, std::string> last_args;
      std::string s = nat_arg(c, rd32(c, a)) + " " + nat_arg(c, rd32(c, a + 4)) + " " + nat_arg(c, rd32(c, a + 8)) + " " +
                      nat_arg(c, rd32(c, a + 12));
      std::string& la = last_args[(uint64_t(I) << 32) | c.r[3]];
      if (s != la) log_write(LogLevel::Info, "flashtrace: %s strat 0x%08X %s", g_nat[I].name.c_str(), c.r[3], s.c_str());
      la = s;
    }
    uint64_t& last = g_nat_seen[(uint64_t(I) << 32) | c.r[3]];
    // WRC_NATIVE_TRACE=2: dead AI strats (class flags + 0x264 with 0x08400000 but without the
    // live-AI bit 0x10) are logged at every call, at most every 0.3 s per native (how a death
    // script loops; docs/STRATS_RCJP8P.md).
    static const bool dead_all = [] { const char* e = std::getenv("WRC_NATIVE_TRACE"); return e && *e == '2'; }();
    bool dead = false;
    if (dead_all && c.r[3] >= 0x80000000u && c.r[3] < 0x81800000u - 0x400u) {
      const uint32_t cls = rd32(c, c.r[3] + 0x264);
      dead = (cls & 0x08400000u) == 0x08400000u && !(cls & 0x10u);
    }
    static std::unordered_map<uint64_t, uint64_t> dead_logged;
    bool dead_log = false;
    if (dead) {
      uint64_t& dl = dead_logged[(uint64_t(I) << 32) | c.r[3]];
      if (dl == 0 || g_ticks - dl > 30) dead_log = true, dl = g_ticks;
    }
    if (last == 0 || g_ticks - last > 100 || dead_log) {
      // The strat's type name: *(*(strat + 0x27C) + 4) (as ass_PrintStrat prints it).
      std::string type = "?";
      if (c.r[3] >= 0x80000000u && c.r[3] < 0x93FFF000u) {
        const uint32_t t = rd32(c, c.r[3] + 0x27C);
        if (t >= 0x80000000u && t < 0x93FFFF00u) type = nat_arg(c, rd32(c, t + 4));
      }
      log_write(LogLevel::Info, "nattrace: %s strat 0x%08X %s args %s %s %s%s", g_nat[I].name.c_str(), c.r[3],
                type.c_str(), nat_arg(c, rd32(c, a)).c_str(), nat_arg(c, rd32(c, a + 4)).c_str(),
                nat_arg(c, rd32(c, a + 8)).c_str(), last ? " (again)" : "");
    }
    last = g_ticks;
  }
  g_nat[I].orig(c);
}
template <int... I>
void nat_register(std::integer_sequence<int, I...>) {
  static constexpr GuestFn fns[] = {nat_wrap<I>...};
  CPU& c = *new CPU{};  // reads only
  int n = 0;
  for (uint32_t e = sym::NativeTableStart; e < sym::NativeTableEnd && n < kMaxNat; e += 4) {  // (name, function) pairs, with gaps
    const uint32_t np = rd32(c, e), fp = rd32(c, e + 4);
    if (np < 0x80004000 || np >= 0x80600000) continue;
    const char* name = reinterpret_cast<const char*>(host(np));
    if (std::strncmp(name, "ass_", 4) != 0) continue;
    GuestFn orig = lookup(fp);  // a native registered before (the use prompt hooks) stays in the chain
    if (!orig) continue;
    g_nat[n] = {orig, name};
    register_native(fp, fns[n]);
    ++n;
    e += 4;
  }
  delete &c;
  log_write(LogLevel::Info, "input: WRC_NATIVE_TRACE: %d strat natives wrapped", n);
}
}  // namespace

namespace {
// What a player without a keyboard needs besides the game's own buttons: clicking the left stick shows the
// controls (unless something is bound to it).
void pad_system(uint32_t w) {
  static uint32_t prev = ~0u;
  static const bool ls_free = [] {
    for (int a = 0; a < kActions; ++a)
      if ((binding(a).pad[0] | binding(a).pad[1]) & kPadLS) return false;
    return true;
  }();
  if (ls_free && (w & ~prev & kPadLS)) controls_toggle();
  prev = w;
}
}  // namespace

#if WRC_HAVE_VULKAN
// Every button picture names an input (gpu/prompts.h): pressed in the mode it is shown in, that input must send the
// picture's own button and nothing else. In menus for the defaults and for changed bindings, in gameplay for the defaults.
int selftest_menus() {
  static const struct {
    const char *what, *keys, *pad;
  } kSets[] = {{"defaults", nullptr, nullptr},
               {"lock moved", "lock=Z", "lock=LB,melee=LT"},
               {"lock on a menu input", "lock=Mouse2,zoom=1", "lock=B,crouch=LT"},
               {"lock unbound", "lock=none", "lock=none"},
               {"arrows walk, digits act", "forward=UpArrow,backward=DownArrow,left=LeftArrow,right=RightArrow,crouch=2,next_weapon=Q,ase=3,zoom=Mouse2",
                "ase=Y,crouch=RS"},
               {"everything on menu inputs", "crouch=Space,jump=J,melee=Backspace,pause=Enter,score=Mouse2,zoom=X",
                "crouch=X,reload=Y,score=Up,spin=Back,pause=Down,zoom=Start,melee=Left,next_grenade=LB"}};
  struct Want {
    const char* name;
    uint32_t bits;
  };
  static const Want kWant[] = {{"A", kA}, {"B", kB}, {"1", kOne}, {"2", kTwo}, {"plus", kPlus}, {"plus_lit", kPlus}, {"minus", kMinus},
                               {"z", kVZ}, {"c", kVC}, {"swing", kVShake}, {"thrust", kVShake}, {"nc_shake", kVNcShake}, {"nc_twist", kVNcShake}};
  static const uint32_t kPadDir[4] = {kUp, kLeft, kDown, kRight};  // Shown's order
  static const float kStickDir[4][2] = {{0, 1}, {-1, 0}, {0, -1}, {1, 0}};
  int bad = 0, checked = 0;
  for (const auto& set : kSets) {
    bindings_override(set.keys, set.pad);
    for (int play = 0; play < (set.keys ? 1 : 2); ++play)
      for (int dev = 0; dev < kDevices; ++dev)
        for (int kind = 0; kind < gpu::prompts::kinds(); ++kind) {
          const std::string name = gpu::prompts::kind_name(kind);
          const bool dpad = name == "dpad", stick = name == "stick";
          if (stick && dev != kDeviceKeyboard) continue;  // the controller's own stick
          const gpu::prompts::Shown s = gpu::prompts::shown_inputs(kind, dev, play != 0);
          for (int i = 0; i < s.n; ++i) {
            uint32_t want = 0, got = 0;
            if (dpad) want = kPadDir[i];
            for (const Want& w : kWant)
              if (name == w.name) want = w.bits;
            float mv[2] = {0, 0};
            if (const uint32_t c = s.c[i]) {
              MapState st;
              got = map_inputs(st, [&](uint32_t code) { return dev == kDeviceKeyboard && code == c; }, dev == kDeviceKeyboard ? 0 : c, play != 0, mv);
            }
            const bool ok = s.c[i] && got == want && mv[0] == (stick ? kStickDir[i][0] : 0) && mv[1] == (stick ? kStickDir[i][1] : 0);
            const std::string in = dev == kDeviceKeyboard ? key_name(s.c[i]) : pad_name(s.c[i], dev - 1);
            ++checked;
            bad += !ok;
            if (!ok || name == "z")
              log_write(ok ? LogLevel::Info : LogLevel::Error, "menus self-test: %s, %s, %s: picture %s shows %s, which sends %05X stick %g %g%s",
                        set.what, play ? "gameplay" : "menus", gpu::prompts::device_name(dev), name.c_str(), in.empty() ? "nothing" : in.c_str(),
                        got, mv[0], mv[1], ok ? "" : " (WRONG)");
          }
        }
  }
  bindings_override(std::getenv("WRC_KEYS"), std::getenv("WRC_PAD"));
  log_write(bad ? LogLevel::Error : LogLevel::Info, "menus self-test: %s (%d inputs checked, %d wrong)", bad ? "FAIL" : "PASS", checked, bad);
  return bad;
}
#endif

int last_device() { return g_last_device.load(); }
bool in_gameplay() { return g_gameplay.load(); }

void input_init(bool devices) {
  if (const char* p = std::getenv("RECOMPLAUNCHER_PAD"))  // the controller that is plugged in: its pictures from the start
    g_last_device = !std::strcmp(p, "playstation") ? kDevicePlayStation : !std::strcmp(p, "xbox") ? kDeviceXbox : kDeviceKeyboard;
  binding(0);  // reads the overrides, logs them
  controls_set_device_probe(&last_device);
  if (devices) pads_init();
  use_prompt_init();
  if (const char* e = std::getenv("WRC_NATIVE_TRACE"); e && *e >= '1' && *e <= '3')  // after use_prompt_init: wraps its hooks
    nat_register(std::make_integer_sequence<int, kMaxNat>{});
  g_devices = devices;
  g_t0 = std::chrono::steady_clock::now();
  if (const char* s = std::getenv("WRC_PAD_SCRIPT")) parse_script(s);
  g_mouselook = devices;  // default on since a live run (2026-11-10); WRC_MOUSELOOK=0 turns it off
  if (const char* m = std::getenv("WRC_MOUSELOOK")) g_mouselook = devices && *m != '0';
  if (const char* m = std::getenv("WRC_MOUSE_SENS")) g_look_sens = float(std::atof(m));
  if (const char* m = std::getenv("WRC_AIM_DEADZONE")) g_aim_dz = float(std::atof(m));
  // Direct aim: default on for real input devices (live run directaim-live, 2026-11-11); headless
  // runs keep the pointer model unless asked, so pad scripts that turn with px / py still work.
  g_direct_aim = devices;
  if (const char* m = std::getenv("WRC_DIRECT_AIM")) g_direct_aim = *m != '0';
  if (const char* m = std::getenv("WRC_AIM_DEG")) g_aim_deg_per_count = float(std::atof(m));
  g_aim_deg_per_count *= g_look_sens;
  if (const char* m = std::getenv("WRC_STICK_SPEED"); m && std::atof(m) > 0) g_stick_speed = float(std::atof(m));
  if (const char* m = std::getenv("WRC_STICK_INVERT")) g_stick_invert = *m == '1';
  if (const char* m = std::getenv("WRC_STICK_CURVE")) g_stick_smooth = *m == '1';
  if (g_direct_aim)
    log_write(LogLevel::Info, "input: direct aim on (WRC_DIRECT_AIM=0 off): %.3f degrees per mouse count, crosshair centred; right stick %.0f degrees/s, %s%s",
              g_aim_deg_per_count, g_stick_speed, g_stick_smooth ? "smooth" : "even", g_stick_invert ? ", inverted" : "");
  if (g_mouselook)
    log_write(LogLevel::Info, "input: mouse look on (WRC_MOUSELOOK=0 off; F2 toggles capture, Esc pause releases / Esc resume captures), sensitivity %.2f",
              g_look_sens);
  log_write(LogLevel::Info, "input: %s", devices ? "keyboard, mouse, Xbox and PlayStation controllers + script" : "script only (headless)");
}

void input_key(uint32_t vk, bool down) {
  vk &= 255;
  if (down) log_once(0x1E000000ull | vk, LogLevel::Info, "input: first press of key 0x%02X%s", vk, g_focused ? "" : " (window not focused: ignored)");
  if (down && g_focused) used(kDeviceKeyboard);
  uint64_t bit = 1ull << (vk & 63);
  if (down) g_keys[vk >> 6].fetch_or(bit);
  else g_keys[vk >> 6].fetch_and(~bit);
}
void input_mouse_button(int b, bool down) {
  if (down) log_once(0x1E100000ull | uint32_t(b), LogLevel::Info, "input: first press of mouse button %d%s", b,
                     g_focused ? "" : " (window not focused: ignored)");
  if (down && g_focused) used(kDeviceKeyboard);
  if (down) g_mouse_buttons.fetch_or(1u << b);
  else g_mouse_buttons.fetch_and(~(1u << b));
}
void input_mouse_pos(float x, float y, bool inside) {
  std::lock_guard<std::mutex> lk(g_mouse_mutex);
  if (x != g_mouse_x || y != g_mouse_y) g_mouse_moved = true;
  g_mouse_x = x;
  g_mouse_y = y;
  g_mouse_inside = inside;
}
void input_focus(bool f) {
  if (f != g_focused.load()) log_write(LogLevel::Info, "input: game window %s focus", f ? "has" : "lost");
  g_focused = f;
  if (!f) {
    for (auto& k : g_keys) k = 0;
    g_mouse_buttons = 0;
    // Park the pointer at the centre: left where it was (often near an edge), the game kept
    // turning, or kept a menu item under it, while the window had no focus.
    std::lock_guard<std::mutex> lk(g_mouse_mutex);
    g_mouse_x = 0.5f;
    g_mouse_y = 0.5f;
    g_mouse_inside = false;
  }
}

bool input_mouselook_enabled() { return g_mouselook; }
int input_take_capture_request() { return g_cap_req.exchange(0); }
void input_set_captured(bool c, bool manual) {
  if (c != g_captured.load()) log_write(LogLevel::Info, "input: mouse %s", c ? "captured (mouse look)" : "released");
  g_captured = c;
  if (manual) g_manual_release = !c;  // F2: stays released until F2 again or the mode changes
  g_dx = 0;
  g_dy = 0;
}
void input_mouse_delta(int dx, int dy) {
  // A clear move of the mouse, not a bump of the desk, hands the prompts back to it.
  static int moved = 0;
  static ULONGLONG since = 0;
  const ULONGLONG now = GetTickCount64();
  if (now - since > 300) moved = 0, since = now;
  if ((moved += std::abs(dx) + std::abs(dy)) > 60) used(kDeviceKeyboard);
  g_dx.fetch_add(dx);
  g_dy.fetch_add(dy);
}

void input_poll(RemoteState& st) {
  ++g_ticks;
  uint32_t b = 0;
  float sx = 0, sy = 0;
  bool have_ptr = false;
  float px = st.pointer_x, py = st.pointer_y;

  // script
  double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
  float smx = 0, smy = 0, srx = 0, sry = 0;
  for (const auto& it : g_script) {
    if (t < it.t0 || t >= it.t1) continue;
    b |= it.buttons;
    if (it.axis == 0) sx = it.value;
    if (it.axis == 1) sy = it.value;
    if (it.axis == 2) { px = it.value; have_ptr = true; }
    if (it.axis == 3) { py = it.value; have_ptr = true; }
    if (it.axis == 4) smx = it.value;
    if (it.axis == 5) smy = it.value;
    if (it.axis == 6) srx = it.value;
    if (it.axis == 7) sry = it.value;
  }
  g_script_mx = smx;
  g_script_my = smy;
  if (!g_devices) stick_turn(srx, sry);
  // Direct aim: counts nobody takes (cutscene, death, a strat that does not read the pointer)
  // are dropped after 0.2 s instead of turning the view all at once later.
  if (g_ticks - g_aim_tick > 20) g_aim_cx = g_aim_cy = 0;

  if (g_devices) {
    // Bindings: the table in bindings.h in gameplay; in menus the fixed inputs below, and the actions whose
    // inputs are not among them (docs/INPUT.md). Menu / gameplay comes from the game itself (title symbols,
    // found by memory diffs): gameplay while a level is loaded and the pause menu is not up. (A byte of
    // 0x8074CF94 used before was part of a 32-bit value, not a flag: it flipped when 01_02 streamed in and
    // left menu bindings on.)
    const bool want_play = game_wants_play();
    if (want_play != g_gameplay.load()) set_mode(want_play);
    const bool play = want_play;
    const PadState ps = pads_read();
    uint32_t pw = ps.buttons;
    if (ps.lt > 0.25f) pw |= kPadLT;
    if (ps.rt > 0.25f) pw |= kPadRT;
    auto axis = [](float v, float dead) { return std::fabs(v) < dead ? 0.0f : v; };
    const float lx = axis(ps.lx, 0.24f), ly = axis(ps.ly, 0.24f);  // XInput's recommended dead zones
    const float stick_rx = axis(ps.rx, 0.265f), stick_ry = -axis(ps.ry, 0.265f);  // screen y grows downwards
    if (pw || lx || ly || stick_rx || stick_ry) used(ps.style == kStylePlayStation ? kDevicePlayStation : kDeviceXbox);
    pad_system(pw);

    static MapState map;
    float mv[2] = {0, 0};
    const bool foc = g_focused.load();
    const uint32_t m = map_inputs(map, [&](uint32_t code) { return foc && key_down(code); }, pw, play, mv);
    b |= m & ~kVNcShake;
    const bool grenade = (m & kVNcShake) != 0;
    bool moving = mv[0] != 0 || mv[1] != 0;
    sx += mv[0];
    sy += mv[1];
    if (lx || ly) {
      sx = lx;
      sy = ly;
      moving = true;
    }
    // A mouse released by hand (F2) or by focus loss is captured again when gameplay has focus
    // and the player moves or clicks.
    if (play && g_mouselook && g_focused && !g_captured.load() && !g_manual_release.load() &&
        (moving || (g_mouse_buttons.load() & 3)))
      g_cap_req = 1;

    // Grenade: one throw per press (a fixed 0.25 s Nunchuk shake), not a shake while held.
    static bool grenade_was = false;
    static uint64_t grenade_until = 0;
    if (grenade && !grenade_was) grenade_until = g_ticks + 25;
    grenade_was = grenade;
    if (g_ticks < grenade_until) b |= kVNcShake;

    // Pointer
    g_aim_stick_x = g_aim_stick_y = 0;  // set again below while direct aim is in gameplay
    if (!g_focused && !ps.connected) {
      g_ptr_x = g_ptr_y = 0.5f;  // no focus: centre (see input_focus)
    } else if (play && g_direct_aim) {
      // Direct aim: the pointer stays at the centre (the native returns the centre to the player
      // strat anyway); mouse counts and the right stick turn the view in the native.
      // Mouse counts stay in g_dx / g_dy for the native; counts nobody takes are dropped (see above).
      if (g_ticks - g_aim_tick > 20) {
        g_dx = 0;
        g_dy = 0;
      }
      stick_turn(ps.rx, ps.ry);
      g_vx = g_vy = 0;
      g_ptr_x = g_ptr_y = 0.5f;
    } else if (play) {
      // Mouse speed (while captured) and the right stick push the pointer away from the centre;
      // the game turns while it is outside its bounding box (mouse look; stops when they stop).
      float dx = float(g_dx.exchange(0)), dy = float(g_dy.exchange(0));
      g_vx += (dx - g_vx) * 0.5f;
      g_vy += (dy - g_vy) * 0.5f;
      // Any movement starts just outside the game's dead zone (the box in which the pointer only
      // moves the crosshair), so the camera turns at once; at rest the pointer is at the centre.
      // The game's smallest dead zone is 32 x 22 of 640 x 448 (Control Options > Wii Remote Dead
      // Zone); WRC_AIM_DEADZONE (default 0.03 of the picture) should be just above its half size.
      constexpr float kGain = 0.006f;  // picture widths per mouse count per 10 ms
      auto axis_ptr = [](float v, float dz) {
        if (std::fabs(v) < 1e-4f) return 0.5f;
        return 0.5f + (v > 0 ? 1.0f : -1.0f) * (dz + std::fabs(v));
      };
      g_ptr_x = axis_ptr(g_vx * kGain * g_look_sens + stick_rx * 0.45f, g_aim_dz);
      g_ptr_y = axis_ptr(g_vy * kGain * g_look_sens + stick_ry * 0.45f, g_aim_dz * 640.0f / 448.0f);
      if (std::fabs(dx) < 0.5f && std::fabs(g_vx) < 0.05f) g_vx = 0;  // settle exactly at the centre
      if (std::fabs(dy) < 0.5f && std::fabs(g_vy) < 0.05f) g_vy = 0;
    } else {
      g_vx = g_vy = 0;
      g_dx = 0;
      g_dy = 0;
      bool moved = false;
      float mx = 0, my = 0;
      {
        std::lock_guard<std::mutex> lk(g_mouse_mutex);
        if (g_mouse_moved && g_mouse_inside) {
          moved = true;
          mx = g_mouse_x;
          my = g_mouse_y;
        }
        g_mouse_moved = false;
      }
      if (moved) {
        g_ptr_x = mx;
        g_ptr_y = my;
      }
      g_ptr_x += stick_rx * 0.012f;  // the stick moves the cursor from where it is
      g_ptr_y += stick_ry * 0.012f;
    }
    g_ptr_x = std::fmax(0.0f, std::fmin(1.0f, g_ptr_x));
    g_ptr_y = std::fmax(0.0f, std::fmin(1.0f, g_ptr_y));
    if (!have_ptr) {  // a script pointer wins
      px = g_ptr_x;
      py = g_ptr_y;
      have_ptr = true;
    }
  }

  if (!g_devices) {  // headless: the mode is still followed (logged), so runs can check it
    bool want = game_wants_play();
    if (want != g_gameplay.load()) set_mode(want);
    static const bool script_inputs = std::any_of(g_script.begin(), g_script.end(), [](const ScriptItem& i) { return i.key || i.pad; });
    if (script_inputs) {  // the script's keys and controller buttons take the players' way
      static MapState map;
      uint32_t pw = 0;
      auto now = [&](const ScriptItem& i) { return t >= i.t0 && t < i.t1; };
      for (const auto& i : g_script)
        if (now(i)) pw |= i.pad;
      float mv[2] = {0, 0};
      b |= map_inputs(map, [&](uint32_t code) {
        return code && std::any_of(g_script.begin(), g_script.end(), [&](const ScriptItem& i) { return i.key == code && now(i); });
      }, pw, want, mv);
      sx += mv[0];
      sy += mv[1];
    }
  }
  // E (kVUse): A while a use prompt is up in gameplay (ammo crate, "to interact"), else Minus. The
  // meaning is fixed when the key goes down: opening the crate clears the prompt while E is held,
  // which must not turn into a reload.
  static bool use_was = false;
  static uint32_t use_bits = 0;
  const bool use = (b & kVUse) != 0;
  if (use && !use_was) {
    use_bits = g_gameplay.load() && g_use_prompt.load() ? kA : kMinus;
    log_write(LogLevel::Info, "input: E -> %s", use_bits == kA ? "A (use prompt)" : "Minus");
  }
  use_was = use;
  if (use) b = (b & ~kVUse) | use_bits;
  static uint32_t last_b = 0;
  static uint8_t last_sx = 0x80, last_sy = 0x80;
  uint8_t nsx = stick_byte(sx), nsy = stick_byte(sy);
  if (b != last_b || ((nsx != last_sx || nsy != last_sy) && (nsx == 0x80 || last_sx == 0x80 || nsy == 0x80 || last_sy == 0x80))) {
    static int n = 0;
    if (++n <= 200)  // the first 200 changes: enough to see what a live run sends
      log_write(LogLevel::Info, "input: buttons %04X%s%s stick %02X %02X", b & 0xFFFF, (b & kVC) ? " C" : "",
                (b & kVZ) ? " Z" : "", nsx, nsy);
    last_b = b;
    last_sx = nsx;
    last_sy = nsy;
  }
  st.buttons = uint16_t(b & 0xFFFF);
  st.c = b & kVC;
  st.z = b & kVZ;
  st.stick_x = stick_byte(sx);
  st.stick_y = stick_byte(sy);
  if (have_ptr) {  // px / py are screen positions; the remote needs the inverse of the game's mapping
    st.pointer_x = (px > 1.5f || px < -0.5f) ? px : to_remote_x(px);  // far outside: leave (off camera)
    st.pointer_y = (py > 1.5f || py < -0.5f) ? py : to_remote_y(py);
  }
  st.pointer_valid = true;
  if (b & kVShake) shake(st.accel, g_ticks, 0x268);
  else { st.accel[0] = 0x200; st.accel[1] = 0x200; st.accel[2] = 0x268; }
  if (b & kVNcShake) shake(st.nc_accel, g_ticks, 0x2CC);
  else { st.nc_accel[0] = 0x200; st.nc_accel[1] = 0x200; st.nc_accel[2] = 0x2CC; }

  // Anything pressed, held or moved since the last poll (a slow rate in an idle pause menu ends here)
  static float last_px = 0, last_py = 0;
  const bool active = b || nsx != 0x80 || nsy != 0x80 || st.pointer_x != last_px || st.pointer_y != last_py;
  last_px = st.pointer_x;
  last_py = st.pointer_y;
  os::frame_rate_idle(*host(sym::GamePausedFlag) != 0, active);
  os::quit_menu_poll();
}

// Direct aim state (guest thread): the strat the native drives and our pitch for it.
namespace {
std::atomic<float> g_yaw_override{std::nanf("")};
uint32_t g_aim_strat = 0;
float g_aim_pitch = 0;  // game units (4096 per turn): the game has no pitch of its own to turn
// The aim pitch lives in the player's camera strat (player + StratCamera), as that strat's X
// angle and its two previous-frame copies.
void write_pitch(CPU& c, uint32_t strat) {
  const uint32_t cam = rd32(c, strat + sym::StratCamera);
  if (cam < 0x80000000u || cam >= 0x81800000u - 0x400u || (cam & 3)) {
    log_once(0x1E200000ull, LogLevel::Warn, "input: direct aim: player strat 0x%08X has no camera (0x%08X): pitch off", strat, cam);
    return;
  }
  for (uint32_t off : {0x00u, 0xB0u, 0xE0u}) wr32(c, cam + sym::StratPitch + off, std::bit_cast<uint32_t>(g_aim_pitch));
}
// The view's vertical angle in radians, as the engine keeps it (what the strat natives ass_SetFOV /
// ass_GetFOV write and read): first camera strat -> camera object -> float. 0 without a camera.
float camera_fov(CPU& c) {
  auto mem1 = [](uint32_t p) { return p >= 0x80000000u && p < 0x81800000u - 0x400u && !(p & 3); };
  const uint32_t cs = rd32(c, sym::CameraStratTable);
  if (!mem1(cs)) return 0;
  const uint32_t cam = rd32(c, cs + 0x304);
  return mem1(cam) ? std::bit_cast<float>(rd32(c, cam + sym::CameraFov)) : 0;
}
float g_aim_yaw_written = 0;  // for WRC_AIM_LOG
// Zoomed in (scope), the turn per count shrinks with the view, so that a mouse move covers the same
// distance on the screen at every zoom: tan(fov / 2) against the unzoomed view's, 600 engine units
// (52.7 degrees). The rifle's scope is 11.7 degrees: without this the picture moved 4.8 times as
// fast. Never above 1. WRC_AIM_ZOOM_SCALE=0: the same angle per count at every zoom, as before.
float zoom_scale(float fov) {
  static const bool on = [] {
    const char* e = std::getenv("WRC_AIM_ZOOM_SCALE");
    return !e || *e != '0';
  }();
  if (!on || !(fov > 0.01f)) return 1.0f;  // no camera (or NaN)
  constexpr float kUnzoomed = 600.0f * 6.2831853f / 4096.0f;
  return std::fmin(1.0f, std::tan(fov * 0.5f) / std::tan(kUnzoomed * 0.5f));
}
}  // namespace

void input_set_yaw_override(float yaw) { g_yaw_override = yaw; }

// From ass_WiiGetPointerPos (once per game frame for the player strat). Returns true when the
// pointer the strat reads should be the centre.
bool direct_aim_apply(CPU& c, uint32_t strat) {
  static auto last = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  const float dt = std::fmin(0.1f, std::chrono::duration<float>(now - last).count());
  last = now;
  if (!g_direct_aim || !g_gameplay.load()) {
    g_aim_cx = g_aim_cy = 0;
    return false;
  }
  g_aim_tick = g_ticks;
  // This frame's motion: all raw mouse counts since the last frame, the stick for the frame's
  // real duration, scripted counts.
  g_aim_cx += float(g_dx.exchange(0)) + g_script_mx * 100.0f * dt;
  g_aim_cy += float(g_dy.exchange(0)) + g_script_my * 100.0f * dt;
  const float stick_x = g_aim_stick_x * dt, stick_y = g_aim_stick_y * dt;  // degrees
  const float fov = camera_fov(c);
  static const bool aim_log = std::getenv("WRC_AIM_LOG") != nullptr;  // dev: turn, view angle, drift
  if (aim_log) {
    // "drift": what the script itself added to the body yaw since our last write.
    static float last_fov = 0;
    static int n = 0;
    const float y = std::bit_cast<float>(rd32(c, strat + sym::StratBodyYaw));
    if (++n <= 2000 || fov != last_fov || n % 30 == 0)
      log_write(LogLevel::Info, "aim: dt %.2f ms, dx %.2f dy %.2f counts, fov %.4f, yaw %.2f drift %.3f pitch %.2f", dt * 1000.0f, g_aim_cx,
                g_aim_cy, fov, y, y - g_aim_yaw_written, g_aim_pitch);
    last_fov = fov;
  }
  if (strat != g_aim_strat) {  // a new player strat (level start, respawn): level view
    log_write(LogLevel::Info, "input: direct aim drives strat 0x%08X", strat);
    g_aim_strat = strat;
    g_aim_pitch = 0;
  }
  constexpr float kUnitsPerDeg = 4096.0f / 360.0f;
  const float zoom = kUnitsPerDeg * zoom_scale(fov);
  float yaw = std::bit_cast<float>(rd32(c, strat + sym::StratBodyYaw)) + (g_aim_cx * g_aim_deg_per_count + stick_x) * zoom;  // mouse right = yaw up
  if (const float o = g_yaw_override.load(); !std::isnan(o)) yaw = o;  // dev aim helper
  yaw = std::fmod(yaw, 4096.0f);
  if (yaw < 0) yaw += 4096.0f;
  wr32(c, strat + sym::StratBodyYaw, std::bit_cast<uint32_t>(yaw));
  g_aim_yaw_written = yaw;
  static const float max_pitch = [] {
    const char* e = std::getenv("WRC_AIM_MAX_PITCH");
    return (e ? float(std::atof(e)) : 75.0f) * kUnitsPerDeg;
  }();
  g_aim_pitch = std::fmax(-max_pitch, std::fmin(max_pitch, g_aim_pitch - (g_aim_cy * g_aim_deg_per_count + stick_y) * zoom));  // mouse down = look down
  write_pitch(c, strat);
  g_aim_cx = g_aim_cy = 0;
  return true;
}

// From ass_ForceCameraUpdate: the script has recomputed its aim pitch from the (centred)
// pointer by now; ours goes back in before the camera and the aim raycast read it.
void direct_aim_camera(CPU& c, uint32_t strat) {
  if (g_direct_aim && strat == g_aim_strat && g_gameplay.load()) write_pitch(c, strat);
}

// Front-end (no level loaded): the next level starts with a level view even if the player strat
// comes back at the same address.
void direct_aim_frontend() { g_aim_strat = 0; }

// From ass_WiiGetPointerPos (guest thread): a strat read the pointer this frame.
void pointer_read() {
  g_ptr_read_tick = g_ticks;
  g_ptr_read_ever = true;
}

}  // namespace wrc::input

namespace wrc::hle {
// Strat native ass_WiiGetPointerPos (0x800FB478): result (x, y, 0) = KPAD pos of the controller
// the script names, from the controller's newest history entry (+0xEC4 index, 236-byte entries,
// pos at +0x24). Same as the original; with direct aim the player strat gets the centre and its
// angles are turned by the mouse first. The original's bytes are checked once: on a mismatch
// (not this build of the game) direct aim stays off.
void ass_WiiGetPointerPos(CPU& c) {
  input::dev_instruction(c);
  os::corpses_frame(c);
  static const bool bytes_ok = [&] {
    static const uint32_t expect[] = {0x9421FFE0, 0x7C0802A6, 0x90010024, 0x93E1001C, 0x7C9F2378, 0x80850000,
                                      0x806DAC88, 0x4BF19565, 0x2C030000, 0x41820044, 0x80830EC4, 0x38000000,
                                      0x1C8400EC, 0x7C632214, 0xC0230024, 0xC0030028};
    for (size_t i = 0; i < std::size(expect); ++i)
      if (rd32(c, sym::AssWiiGetPointerPos + 4 * uint32_t(i)) != expect[i]) {
        log_write(LogLevel::Error, "input: ass_WiiGetPointerPos bytes differ at +0x%zX: direct aim off", i * 4);
        return false;
      }
    return true;
  }();
  const uint32_t strat = c.r[3], out = c.r[4], index = rd32(c, c.r[5]);
  const uint32_t ctl = call_guest(c, sym::WiiControllerForIndex, {rd32(c, sym::WiiControllerManager), index});
  uint32_t x = 0, y = 0;
  if (ctl) {
    const uint32_t e = ctl + uint32_t(int32_t(rd32(c, ctl + 0xEC4)) * 236);
    x = rd32(c, e + 0x24);
    y = rd32(c, e + 0x28);
    input::pointer_read();  // gameplay signal for the input layer
    if (bytes_ok && input::direct_aim_apply(c, strat)) x = y = 0;
  }
  wr32(c, out + 0, x);
  wr32(c, out + 4, y);
  wr32(c, out + 8, 0);
}

// Strat native ass_ForceCameraUpdate (0x800826F8): camera = CameraStratTable[script arg] + 0x304,
// then the camera update. Same as the original, with direct aim's pitch put back first.
void ass_ForceCameraUpdate(CPU& c) {
  static const bool bytes_ok = [&] {
    static const uint32_t expect[] = {0x80040000, 0x3C608062, 0x3863F800, 0x5400103A,
                                      0x7C630214, 0x80635278, 0x80630304, 0x4BFAAF50};
    for (size_t i = 0; i < std::size(expect); ++i)
      if (rd32(c, sym::AssForceCameraUpdate + 4 * uint32_t(i)) != expect[i]) {
        log_write(LogLevel::Error, "input: ass_ForceCameraUpdate bytes differ at +0x%zX: direct aim pitch off", i * 4);
        return false;
      }
    return true;
  }();
  if (bytes_ok) input::direct_aim_camera(c, c.r[3]);
  const uint32_t cam = rd32(c, rd32(c, sym::CameraStratTable + 4 * rd32(c, c.r[4])) + 0x304);
  call_guest(c, sym::CameraUpdate, {cam});
}
}  // namespace wrc::hle
