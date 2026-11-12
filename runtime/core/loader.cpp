#include "core/loader.h"

#include <cstdio>
#include <cstring>
#include <vector>

#include "cpu/guest.h"

namespace wrc {

static uint32_t be32(const std::vector<uint8_t>& b, size_t o) {
  return (uint32_t(b[o]) << 24) | (uint32_t(b[o + 1]) << 16) | (uint32_t(b[o + 2]) << 8) | b[o + 3];
}

uint32_t load_dol(const std::string& path, std::string* err) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) {
    *err = "cannot open " + path;
    return 0;
  }
  std::vector<uint8_t> b;
  std::fseek(f, 0, SEEK_END);
  b.resize(size_t(std::ftell(f)));
  std::fseek(f, 0, SEEK_SET);
  size_t got = std::fread(b.data(), 1, b.size(), f);
  std::fclose(f);
  if (got != b.size() || b.size() < 0x100) {
    *err = "short read: " + path;
    return 0;
  }
  uint32_t bss = be32(b, 0xD8), bss_size = be32(b, 0xDC);
  if (bss_size) std::memset(host(bss), 0, bss_size);
  for (int i = 0; i < 18; ++i) {
    uint32_t off = be32(b, i * 4), addr = be32(b, 0x48 + i * 4), size = be32(b, 0x90 + i * 4);
    if (!size) continue;
    if (size_t(off) + size > b.size()) {
      *err = "DOL section outside the file";
      return 0;
    }
    std::memcpy(host(addr), b.data() + off, size);
  }
  return be32(b, 0xE0);
}

}  // namespace wrc
