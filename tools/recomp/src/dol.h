// DOL image loader (YAGCD "DOL": 7 text + 11 data sections, BSS, entry; big-endian header).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace wrc {

struct DolSection {
  uint32_t addr = 0;
  uint32_t size = 0;
  bool text = false;
  int index = 0;
  std::vector<uint8_t> bytes;
  uint32_t word(uint32_t a) const {
    const uint8_t* p = &bytes[a - addr];
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
  }
  bool contains(uint32_t a) const { return a >= addr && a < addr + size; }
};

struct Dol {
  std::vector<DolSection> sections;
  uint32_t bss_addr = 0, bss_size = 0, entry = 0;
  bool load(const std::string& path, std::string* err);
  // Raw code blob as a single text section at `addr` (test programs assembled with GNU as).
  bool load_raw(const std::string& path, uint32_t addr, std::string* err);
  const DolSection* section_at(uint32_t a) const {
    for (auto& s : sections)
      if (s.contains(a)) return &s;
    return nullptr;
  }
};

}  // namespace wrc
