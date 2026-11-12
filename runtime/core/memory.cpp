#include "core/memory.h"

#include <windows.h>

#include "cpu/guest.h"

namespace wrc {

uint8_t* g_membase = nullptr;

namespace {
using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG,
                                        MEM_EXTENDED_PARAMETER*, ULONG);
HANDLE g_mem1 = nullptr, g_mem2 = nullptr, g_lc = nullptr;

bool map_view(MapViewOfFile3Fn map, HANDLE section, uint32_t guest, uint32_t size) {
  uint8_t* at = g_membase + guest;
  // Carve [at, at + size) out of the placeholder, then replace it with a view of the section.
  if (!VirtualFree(at, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) return false;
  return map(section, GetCurrentProcess(), at, 0, size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) == at;
}
}  // namespace

bool memory_init(const char** err) {
  HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
  auto valloc2 = reinterpret_cast<VirtualAlloc2Fn>(GetProcAddress(kb, "VirtualAlloc2"));
  auto map3 = reinterpret_cast<MapViewOfFile3Fn>(GetProcAddress(kb, "MapViewOfFile3"));
  if (!valloc2 || !map3) {
    *err = "VirtualAlloc2 / MapViewOfFile3 not available (Windows 10 1803 or newer needed)";
    return false;
  }
  g_mem1 = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kMem1Size, nullptr);
  g_mem2 = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kMem2Size, nullptr);
  g_lc = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 64 * 1024, nullptr);
  if (!g_mem1 || !g_mem2 || !g_lc) {
    *err = "CreateFileMapping failed";
    return false;
  }
  const SIZE_T k4G = 0x100000000ull;
  g_membase = static_cast<uint8_t*>(
      valloc2(GetCurrentProcess(), nullptr, k4G, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
  if (!g_membase) {
    *err = "could not reserve 4 GiB of address space for guest memory";
    return false;
  }
  // Views must be 64 KiB granular: the locked cache section is 64 KiB (only 16 KiB are used).
  bool ok = map_view(map3, g_mem1, 0x80000000u, kMem1Size) && map_view(map3, g_mem1, 0xC0000000u, kMem1Size) &&
            map_view(map3, g_mem2, 0x90000000u, kMem2Size) && map_view(map3, g_mem2, 0xD0000000u, kMem2Size) &&
            map_view(map3, g_lc, 0xE0000000u, 64 * 1024);
  if (!ok) {
    *err = "mapping a guest memory view failed";
    return false;
  }
  return true;
}

uint8_t* mem1_phys(uint32_t off) { return g_membase + 0x80000000u + off; }
uint8_t* mem2_phys(uint32_t off) { return g_membase + 0x90000000u + off; }

}  // namespace wrc
