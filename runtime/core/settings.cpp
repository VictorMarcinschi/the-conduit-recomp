// The settings table and settings.ini (settings.h).
#include "core/settings.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace wrc::settings {

static const char* const kWiiMode = "WRC_PC_DEFAULTS";  // =0 skips the PC defaults (launcher/main.cpp)

const std::vector<Setting>& table() {
  static const std::vector<Choice> kOnOff = {{"1", "On", "1"}, {"0", "Off", "0"}};
  static const std::vector<Setting> t = {
      {"video", "resolution", "WRC_RES_SCALE", "Resolution",
       "What the game draws at. The Wii drew 640 x 448; Match Display follows your monitor.", "auto",
       {{"auto", "Match Display", "auto"}, {"native", "Wii (640 x 448)", "1"}, {"720p", "720p", "720p"}, {"1080p", "1080p", "1080p"},
        {"1440p", "1440p", "1440p"}, {"4k", "4K", "4k"}}},
      {"video", "fps", "WRC_FPS", "Frame Rate",
       "60 uses the game's own 60 fps mode, so game speed, physics and movies stay right. The Wii ran at 30.", "60",
       {{"60", "60", "60"}, {"30", "30", "30"}}},
      {"video", "fullscreen", "WRC_FULLSCREEN", "Fullscreen", "Fills the screen without a border. F11 or Alt+Enter switches while you play.",
       "1", kOnOff},
      {"raytracing", "ao", "WRC_RT_AO", "Ambient Occlusion",
       "Soft shading where surfaces meet. Needs a graphics card with ray tracing. F6 switches it while you play.", "0", kOnOff},
      {"raytracing", "bounce", "WRC_RT_GI", "Bounce Light",
       "A little colour from nearby surfaces in the shading. Needs Ambient Occlusion. F7 switches it while you play.", "0", kOnOff},
      {"raytracing", "shadows", "WRC_RT_SHADOWS", "Shadows", "Shadows of the game's own lamps and beacons. F8 switches them while you play.",
       "0", kOnOff},
      {"raytracing", "reflections", "WRC_RT_REFL", "Reflections",
       "Reflections on polished floors, metal and marble. Costs more than the others. F9 switches them while you play.", "0", kOnOff},
      {"gameplay", "bodies", "WRC_KEEP_BODIES", "Fallen Enemies Stay", "On the Wii, defeated enemies dissolve after a few seconds.", "1", kOnOff},
      {"gameplay", "quit_menu", "WRC_QUIT_MENU", "Quit to Desktop in Main Menu", "Adds a button that closes the game at the end of its main menu.", "1",
       kOnOff},
      {"controls", "prompts", "WRC_PROMPTS", "Button Pictures",
       "The game's hints show your keys or your controller's buttons, or the Wii Remote's as on the disc.", "1",
       {{"1", "My Controls", "1"}, {"0", "Wii Remote", "0"}}},
      {"controls", "prompts_device", "WRC_PROMPTS_DEVICE", "Pictures For", "With My Controls: Automatic follows whatever you used last.", "auto",
       {{"auto", "Automatic", ""}, {"keyboard", "Keyboard and Mouse", "keyboard"}, {"xbox", "Xbox", "xbox"},
        {"playstation", "PlayStation", "playstation"}}},
      {"controls", "mouse_aim", "WRC_DIRECT_AIM", "Aiming",
       "Direct: the crosshair stays in the centre; the mouse or the right stick turns the view. Pointer: the Wii Remote's way.", "1",
       {{"1", "Direct", "1"}, {"0", "Pointer", "0"}}},
      {"controls", "mouse_sensitivity", "WRC_MOUSE_SENS", "Mouse Sensitivity", "How far the view turns with the mouse.", "1.00", {}, 0.25f,
       4.0f, 0.05f},
      {"controls", "stick_speed", "WRC_STICK_SPEED", "Stick Turning Speed",
       "Degrees per second with a controller's right stick pushed all the way, for Direct aiming. 180 is a half turn per second.", "80", {},
       40.0f, 360.0f, 10.0f},
      {"controls", "stick_curve", "WRC_STICK_CURVE", "Stick Response",
       "Smooth turns slowly while the right stick is near its centre, for fine aiming. Even follows the stick evenly.", "0",
       {{"0", "Even", ""}, {"1", "Smooth", "1"}}},
      {"controls", "stick_invert", "WRC_STICK_INVERT", "Invert Stick Up and Down", "On: pushing the right stick up looks down. For Direct aiming.", "0",
       {{"1", "On", "1"}, {"0", "Off", ""}}},
      {"controls", "zoom_scale", "WRC_AIM_ZOOM_SCALE", "Slower When Zoomed",
       "Through a scope the mouse and the stick cover the same distance on the screen. Off turns by the same angle at every zoom.", "1", kOnOff},
      {"sound", "mute", "WRC_MUTE", "Sound", "Off closes the sound device altogether.", "0", {{"0", "On", ""}, {"1", "Off", "1"}}},
      {"advanced", "frames_in_flight", "WRC_FRAME_DEFER", "Frames in Flight",
       "The game builds the next frame while the graphics card finishes the last one. Off is the Wii's timing.", "1", kOnOff},
      {"advanced", "present_when_made", "WRC_PRESENT_AT_COPY", "Show Frames When Made",
       "Each frame is shown as soon as it's drawn instead of at the Wii's 60 Hz screen refresh.", "1", kOnOff},
      {"advanced", "preload", "WRC_PRELOAD", "Keep Levels in Memory",
       "Loads a level's files into memory (about 0.4 to 0.7 GB), so the drive isn't read while you play.", "1", kOnOff},
      {"advanced", "shaders", "WRC_SHADER_SPEC", "Shaders per Material",
       "Compiles a faster shader for each material in the background. Less work for the graphics card, same picture.", "1", kOnOff},
      {"advanced", "idle", "WRC_IDLE_FPS", "Slow Down Idle Pause Menu",
       "A pause menu left alone for 30 seconds runs at 20 fps until you touch something, to save power.", "20",
       {{"20", "On", "20"}, {"0", "Off", "0"}}},
      {"advanced", "wii_mode", kWiiMode, "Wii Mode",
       "Turns every PC addition to picture and gameplay off at once, whatever is chosen above: 30 fps, the Wii's resolution, a window.", "0",
       {{"0", "Off", ""}, {"1", "On", "0"}}},
  };
  return t;
}

const Setting* find(const std::string& section, const std::string& key) {
  for (const Setting& s : table())
    if (section == s.section && key == s.key) return &s;
  return nullptr;
}

static fs::path u8path(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

bool load(const std::string& path, Values* out) {
  out->clear();
  std::ifstream f(u8path(path), std::ios::binary);
  if (!f) return false;
  std::string line, section;
  bool first = true;
  while (std::getline(f, line)) {
    if (first && line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);  // a BOM from Notepad
    first = false;
    const auto trim = [](std::string s) {
      const size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
      return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    line = trim(line);
    if (line.empty() || line[0] == ';' || line[0] == '#') continue;
    if (line[0] == '[') {
      section = trim(line.substr(1, line.find(']') - 1));
      continue;
    }
    const size_t eq = line.find('=');
    if (eq != std::string::npos) (*out)[section][trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
  }
  return true;
}

bool save(const std::string& path, const Values& v, std::string* err) {
  std::error_code ec;
  const fs::path p = u8path(path), tmp = u8path(path + ".tmp");
  fs::create_directories(p.parent_path(), ec);
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    f << "; Settings of The Conduit. The launcher writes this file; editing it by hand is fine.\r\n";
    for (const auto& [sec, kv] : v) {
      f << "\r\n[" << sec << "]\r\n";
      for (const auto& [k, x] : kv) f << k << "=" << x << "\r\n";
    }
    f.flush();
    if (!f) {
      if (err) *err = "cannot write " + path;
      return false;
    }
  }
  fs::rename(tmp, p, ec);
  if (ec && err) *err = "cannot write " + path + ": " + ec.message();
  return !ec;
}

std::vector<std::pair<std::string, std::string>> to_env(const Values& v, std::vector<std::string>* notes) {
  std::vector<std::pair<std::string, std::string>> env;
  auto value = [&](const char* sec, const std::string& key, const std::string& def) {
    auto s = v.find(sec);
    if (s == v.end()) return def;
    auto k = s->second.find(key);
    return k == s->second.end() ? def : k->second;
  };
  const bool wii = value("advanced", "wii_mode", "0") == "1";
  for (const Setting& s : table()) {
    const std::string sec = s.section;
    if (wii && s.env != kWiiMode && sec != "controls" && sec != "sound") continue;
    const std::string x = value(s.section, s.key, s.def);
    if (s.choices.empty()) {
      char* end = nullptr;
      float f = std::strtof(x.c_str(), &end);
      if (end == x.c_str() || !(f >= s.min && f <= s.max)) {
        if (notes) notes->push_back(std::string(s.key) + "=" + x + " is not a number from " + std::to_string(s.min) + " to " + std::to_string(s.max));
        f = std::strtof(s.def, nullptr);
      }
      char b[32];
      std::snprintf(b, sizeof b, s.step < 1 ? "%.2f" : "%.0f", f);
      env.emplace_back(s.env, b);
      continue;
    }
    const auto pick = [&](const std::string& want) {
      return std::find_if(s.choices.begin(), s.choices.end(), [&](const Choice& c) { return want == c.value; });
    };
    auto c = pick(x);
    if (c == s.choices.end()) {
      if (notes) notes->push_back(std::string(s.key) + "=" + x + " is not a choice");
      c = pick(s.def);
    }
    if (*c->env) env.emplace_back(s.env, c->env);
  }
  for (const auto& [sec, var] : {std::pair{"keys", "WRC_KEYS"}, std::pair{"pad", "WRC_PAD"}}) {
    std::string b;
    if (auto s = v.find(sec); s != v.end())
      for (const auto& [k, x] : s->second)
        if (!x.empty()) b += (b.empty() ? "" : ",") + k + "=" + x;
    if (!b.empty()) env.emplace_back(var, b);
  }
  return env;
}

std::string apply(const std::string& user_dir) {
  Values v;
  std::vector<std::string> notes;
  const std::string path = user_dir + "/settings.ini";
  const bool found = load(path, &v);
  if (!found) return "settings: no settings.ini in " + user_dir;
  std::string line = "settings: " + path + ":";
  for (const auto& [k, x] : to_env(v, &notes)) {
    const char* e = std::getenv(k.c_str());
    if (e && *e) {
      line += " (" + k + " set outside)";
      continue;
    }
    _putenv_s(k.c_str(), x.c_str());
    line += " " + k + "=" + x;
  }
  for (const std::string& n : notes) line += "; ignored: " + n;
  return line;
}

int selftest(const std::string& dir) {
  int bad = 0;
  auto check = [&](bool ok, const char* what) {
    std::printf("settings %s: %s\n", ok ? "ok  " : "FAIL", what);
    bad += !ok;
  };
  const std::string p = dir + "/settings_test.ini";
  Values v, w;
  v["video"]["resolution"] = "4k";
  v["video"]["fps"] = "30";
  v["controls"]["mouse_sensitivity"] = "1.5";
  v["keys"]["melee"] = "V|Mouse4";
  std::string err;
  check(save(p, v, &err) && load(p, &w) && v == w, "written and read back");
  std::vector<std::string> notes;
  auto env = to_env(w, &notes);
  auto get = [&](const char* k) {
    for (auto& [a, b] : env)
      if (a == k) return b;
    return std::string("-");
  };
  check(notes.empty() && get("WRC_RES_SCALE") == "4k" && get("WRC_FPS") == "30" && get("WRC_MOUSE_SENS") == "1.50" &&
            get("WRC_KEYS") == "melee=V|Mouse4" && get("WRC_MUTE") == "-" && get("WRC_FULLSCREEN") == "1",
        "values become variables, defaults fill the rest");
  check(get("WRC_STICK_SPEED") == "80" && get("WRC_STICK_CURVE") == "-" && get("WRC_STICK_INVERT") == "-", "stick defaults");
  v["controls"]["stick_speed"] = "180";
  v["controls"]["stick_curve"] = v["controls"]["stick_invert"] = "1";
  env = to_env(v, &notes);
  check(notes.empty() && get("WRC_STICK_SPEED") == "180" && get("WRC_STICK_CURVE") == "1" && get("WRC_STICK_INVERT") == "1", "stick settings");
  v["video"]["fps"] = "9000";
  v["controls"]["mouse_sensitivity"] = "fast";
  env = to_env(v, &notes);
  check(notes.size() == 2 && get("WRC_FPS") == "60" && get("WRC_MOUSE_SENS") == "1.00", "bad values fall back to the default");
  v["advanced"]["wii_mode"] = "1";
  env = to_env(v, nullptr);
  check(get("WRC_PC_DEFAULTS") == "0" && get("WRC_FPS") == "-" && get("WRC_RES_SCALE") == "-" && get("WRC_KEYS") == "melee=V|Mouse4",
        "Wii Mode leaves the picture to the game and keeps the controls");
  bool defs = true;
  for (const Setting& s : table())
    defs &= s.choices.empty() ? std::atof(s.def) >= s.min && std::atof(s.def) <= s.max
                              : std::any_of(s.choices.begin(), s.choices.end(), [&](const Choice& c) { return std::string(c.value) == s.def; });
  check(defs, "every default is one of the choices");
  return bad ? 1 : 0;
}

}  // namespace wrc::settings
