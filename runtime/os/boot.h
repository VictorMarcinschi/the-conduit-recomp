// Boot environment: what the Wii's apploader and IOS leave in memory before __start runs.
#pragma once
#include <cstdint>
#include <string>

#include "cpu/guest.h"

namespace wrc::os {

struct BootOptions {
  std::string disc_root;  // extracted partition root (contains sys/ and files/)
  uint32_t tv_format = 5;  // 0x800000CC: 0 NTSC, 1 PAL, 2 MPAL, 5 EURGB60 (forced: 60 Hz, docs)
};

// Writes the low-memory globals, copies the disc header, bi2 and FST into MEM1 (as the
// apploader does). Returns false with a message.
bool boot_environment(CPU& c, const BootOptions& o, std::string* err);

}  // namespace wrc::os
