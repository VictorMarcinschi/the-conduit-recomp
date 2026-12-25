// Low-memory globals as the apploader / IOS leave them. Values and meanings: WiiBrew "Memory map"
// (https://wiibrew.org/wiki/Memory_map, fetched 2026-11-10) unless noted; how this title's
// OSInit consumes them: docs/BOOT_RCJP8P.md.
#include "os/boot.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

#include "core/log.h"
#include "hw/timebase.h"

namespace wrc::os {
namespace {
bool read_file(const std::filesystem::path& p, std::vector<uint8_t>* out) {
  FILE* f = _wfopen(p.c_str(), L"rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  out->resize(size_t(std::ftell(f)));
  std::fseek(f, 0, SEEK_SET);
  bool ok = std::fread(out->data(), 1, out->size(), f) == out->size();
  std::fclose(f);
  return ok;
}
uint32_t be32(const std::vector<uint8_t>& b, size_t o) {
  return (uint32_t(b[o]) << 24) | (uint32_t(b[o + 1]) << 16) | (uint32_t(b[o + 2]) << 8) | b[o + 3];
}
}  // namespace

bool boot_environment(CPU& c, const BootOptions& o, std::string* err) {
  namespace fs = std::filesystem;
  fs::path sys = fs::path(o.disc_root) / "sys";
  std::vector<uint8_t> boot, bi2, fst;
  if (!read_file(sys / "boot.bin", &boot) || boot.size() < 0x440 || !read_file(sys / "bi2.bin", &bi2) ||
      !read_file(sys / "fst.bin", &fst)) {
    *err = "cannot read sys/boot.bin, bi2.bin, fst.bin under " + o.disc_root;
    return false;
  }
  // Top of MEM1 as the apploader leaves it: FST at the very top, bi2 below it, arena high below.
  const uint32_t mem1_end = 0x81800000u;
  uint32_t fst_addr = (mem1_end - uint32_t(fst.size()) - 0x20) & ~0x1Fu;
  uint32_t bi2_addr = (fst_addr - uint32_t(bi2.size())) & ~0x1Fu;
  std::memcpy(host(fst_addr), fst.data(), fst.size());
  std::memcpy(host(bi2_addr), bi2.data(), bi2.size());

  std::memset(host(0x80000000u), 0, 0x100);
  std::memcpy(host(0x80000000u), boot.data(), 0x20);  // disc ID, maker, disc number, version
  wr32(c, 0x80000018, 0x5D1C9EA3);    // Wii disc magic
  wr32(c, 0x8000001C, 0);             // GameCube magic: not a GC disc
  wr32(c, 0x80000020, 0x0D15EA5E);    // standard boot code
  wr32(c, 0x80000024, 1);             // version (apploader)
  wr32(c, 0x80000028, 0x01800000);    // physical MEM1 size
  wr32(c, 0x8000002C, 0x00000023);    // production board model (WiiBrew typical value)
  wr32(c, 0x80000030, 0);             // arena low: 0 -> OSInit uses the DOL's __ArenaLo
  wr32(c, 0x80000034, bi2_addr);      // arena high
  wr32(c, 0x80000038, fst_addr);      // FST
  wr32(c, 0x8000003C, uint32_t(fst.size()));  // maximum FST size
  wr32(c, 0x800000C4, 0xFFFFFF00);    // user interrupt mask (WiiBrew typical)
  wr32(c, 0x800000C8, 0);             // OS interrupt mask
  const uint32_t tv_format = boot[3] == 'E' ? 0 : o.tv_format;  // USA disc: NTSC
  wr32(c, 0x800000CC, tv_format);     // TV format
  wr32(c, 0x800000EC, 0x81800000);    // debugger monitor address (none: top of MEM1)
  wr32(c, 0x800000F0, 0x01800000);    // simulated memory size
  wr32(c, 0x800000F4, bi2_addr);      // bi2.bin copy
  wr32(c, 0x800000F8, 243000000);     // bus clock 0x0E7BE2C0
  wr32(c, 0x800000FC, 729000000);     // CPU clock 0x2B73A840
  wr32(c, 0x800030E8, 0);             // debug info
  wr32(c, 0x800030F0, 0);             // DOL execute parameters
  // System time since 2000-01-01 in time-base ticks, offset against the time base (0 at boot):
  // __OSGetSystemTime adds it (meaning from WiiBrew; unit per this console's 60.75 MHz bus / 4).
  {
    using namespace std::chrono;
    auto since2000 = system_clock::now() - sys_days{year{2000} / January / 1};
    int64_t ticks = int64_t(duration_cast<microseconds>(since2000).count()) * int64_t(hw::kTimebaseHz) / 1000000 -
                    int64_t(hw::tb_now());
    wr64(c, 0x800030D8, uint64_t(ticks));
  }
  // Wii-specific region (0x80003100-0x8000319C).
  wr32(c, 0x80003100, 0x01800000);    // physical MEM1 size
  wr32(c, 0x80003104, 0x01800000);    // simulated MEM1 size
  wr32(c, 0x8000310C, 0);             // MEM1 arena start: 0 -> DOL __ArenaLo (see OSInit)
  wr32(c, 0x80003110, bi2_addr);      // MEM1 arena end
  wr32(c, 0x80003118, 0x04000000);    // physical MEM2 size
  wr32(c, 0x8000311C, 0x04000000);    // simulated MEM2 size
  // MEM2 layout is IOS-dependent: WiiBrew's example column is IOS9 (0x93400000 / 0x933E0000).
  // IOS55 values from Dolphin's IOS memory table (Source/Core/Core/IOS/VersionInfo.cpp, facts
  // only); with the IOS9 values the game's 2 MB MEM2 allocation at boot fails.
  wr32(c, 0x80003120, 0x93600000);    // end of MEM2 addressable to the PPC
  wr32(c, 0x80003124, 0x90000800);    // usable MEM2 start
  wr32(c, 0x80003128, 0x935E0000);    // usable MEM2 end
  wr32(c, 0x80003130, 0x935E0000);    // IOS IPC buffer start
  wr32(c, 0x80003134, 0x93600000);    // IOS IPC buffer end
  wr32(c, 0x80003138, 0x00000011);    // Hollywood version
  wr32(c, 0x80003140, 0x0037161F);    // IOS55 v5663 (TMD asks for IOS55; same value in Dolphin's table)
  wr32(c, 0x80003144, 0x00030110);    // IOS55 build date (Dolphin IOS table; OSInit prints it)
  wr32(c, 0x80003148, 0x93600000);    // IOS reserved heap start
  wr32(c, 0x8000314C, 0x93620000);    // IOS reserved heap end
  wr32(c, 0x80003158, 0x0000FF01);    // GDDR vendor code (Dolphin IOS table; WiiBrew example 0xFF16)
  wr8(c, 0x8000315C, 0x80);           // boot program marker: not 0x81 (OSInit panics on 0x81)
  wr8(c, 0x8000315D, 0x00);           // apploader DI mode marker: not 0x81 (OSInit panics on 0x81)
  wr16(c, 0x8000315E, 0x0113);        // boot program version
  wr32(c, 0x80003160, 0);             // init semaphore
  wr32(c, 0x80003164, 0);             // not in GC (MIOS) mode
  std::memcpy(host(0x80003180), boot.data(), 4);  // game ID for the WC24 check
  wr8(c, 0x80003184, 0x80);           // application type: disc
  wr8(c, 0x80003186, 0x00);
  wr32(c, 0x80003188, 0x0037161F);    // minimum IOS version: OSInit requires same IOS, >= this
  wr32(c, 0x8000318C, 0);
  wr32(c, 0x80003190, 0);
  wr32(c, 0x80003194, 0);             // partition type: data
  wr32(c, 0x80003198, 0x0F800000 >> 2);  // data partition offset; the >> 2 scaling is unverified
  wr8(c, 0x8000319C, 0x80);           // single-layer disc
  log_write(LogLevel::Info, "boot env: FST 0x%08X (%zu bytes), bi2 0x%08X, TV format %u", fst_addr, fst.size(),
            bi2_addr, tv_format);
  return true;
}

}  // namespace wrc::os
