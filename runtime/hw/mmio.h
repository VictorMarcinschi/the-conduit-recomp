// Hardware register dispatch for 0xCC000000-0xCFFFFFFF.
#pragma once
#include <cstdint>

#include "cpu/guest.h"

namespace wrc::hw {

struct MmioBlock {
  const char* name;
  uint32_t base;  // exact guest address, e.g. 0xCC003000 (register 0xCD... blocks separately)
  uint32_t size;
  // Accesses arrive with the offset from `base` and the access size (1, 2, 4).
  uint32_t (*read)(CPU& c, uint32_t off, uint32_t size);
  void (*write)(CPU& c, uint32_t off, uint32_t size, uint32_t value);
};

// Register a block (called from each device's init). A block may sit inside a larger one: the
// smallest block containing an address handles it.
void register_block(const MmioBlock& b);
extern void (*g_gather_write)(CPU& c, uint32_t off, uint32_t size, uint32_t v);  // 0xCC008000, set by gx_init

}  // namespace wrc::hw
