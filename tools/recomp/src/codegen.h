// Guest functions -> C++ source.
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>

#include "analysis.h"

namespace wrc {

struct CodegenConfig {
  std::string out_dir;
  int chunks = 64;  // generated translation units (parallel compile)
  // Functions replaced by native runtime code: address -> C++ function name in namespace wrc::hle.
  std::map<uint32_t, std::string> hle;
  // HLE entries marked "wrap" (third word): the original is still generated as f_<addr>_orig and
  // f_<addr> first calls `bool hle::<name>(CPU&)`; true = handled (returns to the caller), false =
  // the original runs (with whatever the hook changed in the registers).
  std::set<uint32_t> wrap;
  bool load_hle(const std::string& path, std::string* err);
  // Title addresses for the runtime (symbols.txt next to hle.txt): emitted as wrc::sym::<name>.
  std::map<std::string, uint32_t> symbols;
  bool load_symbols(const std::string& path, std::string* err);
  bool poll_backedges = true;  // interrupt safe points at loop back-edges
};

struct CodegenStats {
  size_t functions = 0, instructions = 0, hle = 0, tail_calls = 0, fallthroughs = 0, switch_tables = 0,
         indirect_jumps = 0, indirect_calls = 0;
};

bool generate(const Analysis& an, const CodegenConfig& cfg, CodegenStats* stats, std::string* err);

}  // namespace wrc
