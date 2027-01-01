// SPRs, MSR, system instructions and hardware-register access from generated code.
#include <vector>

#include "core/log.h"
#include "cpu/guest.h"
#include "hw/mmio.h"
#include "hw/timebase.h"

namespace wrc {

std::atomic<uint32_t> g_irq_pending{0};
void (*g_safe_point_hook)(CPU& c) = nullptr;  // set by the OS layer (os/interrupts.cpp)

void safe_point(CPU& c) {
  if (!(c.msr & 0x8000) && g_irq_pending.load(std::memory_order_relaxed) == 2) return;  // still waiting for EE
  if (g_safe_point_hook) g_safe_point_hook(c);
}

// ---- hardware registers ----------------------------------------------------------------------
namespace hw {
void (*g_gather_burst)(const uint8_t* bytes) = nullptr;
namespace {
std::vector<MmioBlock> g_blocks;
// Which block answers a register, per word of the three 64 KB areas in use (0xCC00, 0xCD00, 0xCD80):
// 0 not looked up yet, 0xFF none, else index + 1. Filled on first use.
uint8_t g_where[3][0x4000];
// Exact addresses: 0xCC... are the legacy Flipper blocks (CP, PE, VI, PI, MI, DSP), 0xCD... are
// Hollywood's (IPC 0xCD000000, DI / SI / EXI / AI at 0xCD006xxx, 0xCD800000); not mirrors.
// The smallest block containing the address wins, so a device can own a few registers inside a
// larger block (the GX FIFO registers 0xCC00300C-0x17 inside PI).
const MmioBlock* search(uint32_t ea) {
  const MmioBlock* best = nullptr;
  for (auto& b : g_blocks)
    if (ea >= b.base && ea < b.base + b.size && (!best || b.size < best->size)) best = &b;
  return best;
}
const MmioBlock* find(uint32_t ea) {
  const uint32_t hi = ea >> 16;
  const int area = hi == 0xCC00 ? 0 : hi == 0xCD00 ? 1 : hi == 0xCD80 ? 2 : -1;
  if (area < 0) return search(ea);
  uint8_t& w = g_where[area][(ea & 0xFFFF) >> 2];
  if (!w) {
    const MmioBlock* b = search(ea);
    w = b ? uint8_t(b - g_blocks.data() + 1) : 0xFF;
  }
  return w == 0xFF ? nullptr : &g_blocks[w - 1];
}
}  // namespace
void register_block(const MmioBlock& b) {
  if ((b.base | b.size) & 3) fatal("register block %s is not word aligned", b.name);
  if (g_blocks.size() >= 0xFE) fatal("too many register blocks");
  g_blocks.push_back(b);
  std::memset(g_where, 0, sizeof g_where);
}
}  // namespace hw

namespace {
void unhandled_mmio(CPU& c, const char* what, uint32_t ea, uint32_t size, uint32_t v) {
  log_once((uint64_t(ea) << 8) | size | (what[0] == 'w' ? 0x80 : 0), LogLevel::Warn,
           "unhandled hardware register %s%u 0x%08X (value 0x%X, function 0x%08X)", what, size * 8, ea, v, c.pc);
}
uint32_t mmio_read(CPU& c, uint32_t ea, uint32_t size) {
  if (const hw::MmioBlock* b = hw::find(ea)) return b->read(c, ea - b->base, size);
  unhandled_mmio(c, "read", ea, size, 0);
  return 0;
}
void mmio_write(CPU& c, uint32_t ea, uint32_t size, uint32_t v) {
  // The write-gather pipe takes nearly all register writes (every GX command and vertex).
  if (is_gather(ea)) [[likely]]
    return gather_put(size, v);
  if (const hw::MmioBlock* b = hw::find(ea)) return b->write(c, ea - b->base, size, v);
  unhandled_mmio(c, "write", ea, size, v);
}
}  // namespace

GatherPipe g_gather;
void gather_flush() {
  if (hw::g_gather_burst) hw::g_gather_burst(g_gather.bytes);
  std::memcpy(g_gather.bytes, g_gather.bytes + 32, 4);
  g_gather.n -= 32;
}

uint32_t mmio_read32(CPU& c, uint32_t ea) { return mmio_read(c, ea, 4); }
uint16_t mmio_read16(CPU& c, uint32_t ea) { return uint16_t(mmio_read(c, ea, 2)); }
uint8_t mmio_read8(CPU& c, uint32_t ea) { return uint8_t(mmio_read(c, ea, 1)); }
void mmio_write32(CPU& c, uint32_t ea, uint32_t v) { mmio_write(c, ea, 4, v); }
void mmio_write16(CPU& c, uint32_t ea, uint16_t v) { mmio_write(c, ea, 2, v); }
void mmio_write8(CPU& c, uint32_t ea, uint8_t v) { mmio_write(c, ea, 1, v); }

// ---- SPRs ------------------------------------------------------------------------------------
void mtspr(CPU& c, uint32_t spr, uint32_t v) {
  switch (spr) {
    case 22: hw::dec_write(v); return;
    case 284: hw::tb_write(false, v); return;  // TBL
    case 285: hw::tb_write(true, v); return;   // TBU
    case 26: c.srr0 = v; return;
    case 27: c.srr1 = v; return;
    case 18: c.dsisr = v; return;
    case 19: c.dar = v; return;
    case 272: case 273: case 274: case 275: c.sprg[spr - 272] = v; return;
    case 1008: c.hid0 = v; return;
    case 920: c.hid2 = v; return;
    case 1011: c.hid4 = v; return;
    case 921: c.wpar = v; return;  // write-gather pipe address (GX FIFO, Phase 5)
    case 922: c.dmau = v; return;
    case 923:
      c.dmal = v;
      if (v & 2) log_once(0xD3A1ull, LogLevel::Warn, "locked-cache DMA requested (DMAL 0x%08X, function 0x%08X): not implemented", v, c.pc);
      return;
    case 1017: c.l2cr = v; return;
    case 952: c.mmcr0 = v; return;
    case 956: c.mmcr1 = v; return;
    case 953: case 954: case 957: case 958: return;  // performance counters: not modelled
    case 1009: case 1010: case 1013: case 1019: case 1020: case 1021: case 1022: case 1023: return;  // HID1, IABR, DABR, ICTC, THRMx
    default:
      if (spr >= 528 && spr <= 543) return;  // IBAT / DBAT: no MMU in the runtime
      if (spr >= 0x10000) return;            // segment registers: no MMU in the runtime
      log_once(0x5B0000000000ull | spr, LogLevel::Warn, "mtspr %u = 0x%08X not handled (function 0x%08X)", spr, v, c.pc);
  }
}

uint32_t mfspr(CPU& c, uint32_t spr) {
  switch (spr) {
    case 22: return hw::dec_read();
    case 26: return c.srr0;
    case 27: return c.srr1;
    case 18: return c.dsisr;
    case 19: return c.dar;
    case 272: case 273: case 274: case 275: return c.sprg[spr - 272];
    case 1008: return c.hid0;
    case 920: return c.hid2;
    case 1011: return c.hid4;
    case 921: return c.wpar;
    case 922: return c.dmau;
    case 923: return c.dmal;
    case 1017: return c.l2cr;
    case 287: return 0x00087102;  // PVR (Broadway family value as read by OS code)
    default:
      if (spr >= 528 && spr <= 543) return 0;
      if (spr >= 0x10000) return 0;
      log_once(0x5C0000000000ull | spr, LogLevel::Warn, "mfspr %u not handled (function 0x%08X)", spr, c.pc);
      return 0;
  }
}

uint32_t mftb(CPU&, uint32_t tbr) {
  uint64_t tb = hw::tb_now();
  return tbr == 269 ? uint32_t(tb >> 32) : uint32_t(tb);
}

void mtmsr(CPU& c, uint32_t v) {
  bool ee_on = !(c.msr & 0x8000) && (v & 0x8000);
  c.msr = v;
  if (ee_on && g_irq_pending.load(std::memory_order_relaxed)) safe_point(c);  // interrupts re-enabled
}

// The only system-call handler the RVL OS installs (__OSSystemCallVector, copied to 0xC00) sets
// HID0[ABE], syncs, restores HID0 and returns: a memory barrier, used after DCFlushRange. Guest
// memory is coherent on the host, so nothing to do (docs/BOOT_RCJP8P.md).
void sc(CPU& c, uint32_t pc) {
  log_once(0x5C5Cull, LogLevel::Info, "sc at 0x%08X (function 0x%08X): system-call sync, no-op on the host", pc, c.pc);
}
// rfi in recompiled code: only the "return to the caller with a new MSR" form is supported
// (SRR0 == LR, as the OS's real-mode BAT routines end); MSR <- SRR1, then the generated code
// returns like blr. Any other rfi would jump to an arbitrary address: fail loudly.
void rfi(CPU& c, uint32_t pc) {
  if (c.srr0 != c.lr)
    fatal("rfi at 0x%08X to SRR0=0x%08X (LR 0x%08X, function 0x%08X): only rfi to LR is supported", pc, c.srr0, c.lr,
          c.pc);
  c.msr = c.srr1;
}
void trap(CPU& c, uint32_t pc) { fatal("trap at 0x%08X (function 0x%08X)", pc, c.pc); }

void dcbz(CPU& c, uint32_t ea) {
  ea &= ~31u;
  for (uint32_t i = 0; i < 32; i += 4) wr32(c, ea + i, 0);
}
void dcbz_l(CPU& c, uint32_t ea) { dcbz(c, ea); }
void icbi(CPU& c, uint32_t ea) {
  // Expected for code the OS copies but never runs here (exception vectors); a write to code
  // that does run would need the recompiler, so the first occurrence is logged.
  log_once(0x1CB1ull, LogLevel::Info, "icbi 0x%08X (function 0x%08X): instruction cache flush ignored, code is static",
           ea, c.pc);
}

}  // namespace wrc
