// Guest physical memory with real aliases for the cached / uncached mirrors.
#pragma once
#include <cstdint>

namespace wrc {

constexpr uint32_t kMem1Size = 24u * 1024 * 1024;  // MEM1 (1T-SRAM), WiiBrew "Memory map"
constexpr uint32_t kMem2Size = 64u * 1024 * 1024;  // MEM2 (GDDR3)
constexpr uint32_t kLockedCacheSize = 16u * 1024;  // L1 data cache locked half (750CL UM, "locked cache")

// Reserves 4 GiB of host address space and maps MEM1 at 0x80000000 + 0xC0000000, MEM2 at
// 0x90000000 + 0xD0000000 and the locked cache at 0xE0000000 as views of shared sections, so
// both mirrors are the same physical pages. Sets g_membase. Returns false with a message.
bool memory_init(const char** err);

// Host pointer to MEM1 / MEM2 by physical offset (for DMA from emulated hardware).
uint8_t* mem1_phys(uint32_t off);
uint8_t* mem2_phys(uint32_t off);

}  // namespace wrc
