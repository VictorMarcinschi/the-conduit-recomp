// The player's settings: one table for the game (which reads settings.ini at start), the launcher's menus
// (frontend/) and recomplauncher.json, so all of them always offer the same things.
//
// <user folder>/settings.ini, one section per kind:
//   [video] [raytracing] [gameplay] [controls] [sound] [advanced]   key=value as in table()
//   [keys] [pad]                 <action>=<input>|<input> as in input/bindings.h
// Each entry becomes the environment variable the runtime reads. A variable that is already set wins (test
// runs, RecompLauncher's own switches). Header-only data; settings.cpp has no dependency on the runtime.
#pragma once
#include <map>
#include <string>
#include <vector>

namespace wrc::settings {

struct Choice {
  const char* value;  // in settings.ini
  const char* label;  // in the menus
  const char* env;    // the variable's value ("" = leave it unset)
};
struct Setting {
  const char* section;
  const char* key;
  const char* env;    // the variable it sets
  const char* label;
  const char* help;
  const char* def;    // a choice's value, or the number of a slider
  std::vector<Choice> choices;                  // empty: a slider
  float min = 0, max = 0, step = 0;
};
const std::vector<Setting>& table();
const Setting* find(const std::string& section, const std::string& key);

using Values = std::map<std::string, std::map<std::string, std::string>>;  // section -> key -> value
bool load(const std::string& path, Values* out);                           // false: no file
bool save(const std::string& path, const Values& v, std::string* err);

// The variables the values stand for (unknown or invalid entries fall back to the default and are listed in notes).
std::vector<std::pair<std::string, std::string>> to_env(const Values& v, std::vector<std::string>* notes);
// The game at start (with a window): reads <user>/settings.ini, when there is one, and fills the variables that are
// not set yet. Returns a log line.
std::string apply(const std::string& user_dir);

int selftest(const std::string& dir);

}  // namespace wrc::settings
