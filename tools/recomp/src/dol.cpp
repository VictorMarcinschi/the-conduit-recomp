#include "dol.h"

#include <cstdio>

namespace wrc {

static uint32_t be32(const std::vector<uint8_t>& b, size_t o) {
  return (uint32_t(b[o]) << 24) | (uint32_t(b[o + 1]) << 16) | (uint32_t(b[o + 2]) << 8) | b[o + 3];
}

bool Dol::load(const std::string& path, std::string* err) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) {
    *err = "cannot open " + path;
    return false;
  }
  std::vector<uint8_t> b;
  std::fseek(f, 0, SEEK_END);
  b.resize(size_t(std::ftell(f)));
  std::fseek(f, 0, SEEK_SET);
  size_t got = std::fread(b.data(), 1, b.size(), f);
  std::fclose(f);
  if (got != b.size() || b.size() < 0x100) {
    *err = "short read / not a DOL: " + path;
    return false;
  }
  for (int i = 0; i < 18; ++i) {
    uint32_t off = be32(b, i * 4), addr = be32(b, 0x48 + i * 4), size = be32(b, 0x90 + i * 4);
    if (!size) continue;
    if (size_t(off) + size > b.size()) {
      *err = "section outside file";
      return false;
    }
    DolSection s;
    s.addr = addr;
    s.size = size;
    s.text = i < 7;
    s.index = i;
    s.bytes.assign(b.begin() + off, b.begin() + off + size);
    sections.push_back(std::move(s));
  }
  bss_addr = be32(b, 0xD8);
  bss_size = be32(b, 0xDC);
  entry = be32(b, 0xE0);
  return true;
}

bool Dol::load_raw(const std::string& path, uint32_t addr, std::string* err) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) {
    *err = "cannot open " + path;
    return false;
  }
  DolSection s;
  std::fseek(f, 0, SEEK_END);
  s.bytes.resize(size_t(std::ftell(f)));
  std::fseek(f, 0, SEEK_SET);
  size_t got = std::fread(s.bytes.data(), 1, s.bytes.size(), f);
  std::fclose(f);
  if (got != s.bytes.size() || (s.bytes.size() & 3)) {
    *err = "bad blob " + path;
    return false;
  }
  s.addr = addr;
  s.size = uint32_t(s.bytes.size());
  s.text = true;
  s.index = 0;
  sections.push_back(std::move(s));
  entry = addr;
  return true;
}

}  // namespace wrc
