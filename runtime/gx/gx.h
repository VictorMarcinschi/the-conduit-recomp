// GX: write-gather pipe, command processor (CP), pixel engine (PE) registers and the native
// command-stream parser. The parser (gx_core.cpp) is shared by the runtime and the standalone
// capture replay (tools/gxreplay); memory and events go through Hooks.
#pragma once
#include <string>
#include <cstdint>

namespace wrc::gx {

void gx_init();  // runtime: MMIO blocks, hooks (command_processor.cpp)
std::string cp_debug_state();  // FIFO pointers, CP thread state, PE (heartbeat, stall reports)

// Register state as loaded through the FIFO (YAGCD "GX" / "CP" / "XF" / "BP" sections).
struct GxState {
  uint32_t cp[0x100];     // CP registers (VCD 0x50 / 0x60, VAT 0x70-0x9F, arrays 0xA0-0xBF)
  uint32_t bp[0x100];     // BP registers (24-bit values)
  uint32_t xf[0x1058];    // XF memory 0x0000-0x0FFF + registers 0x1000-0x1057
  uint32_t bp_mask;       // mask for the next BP write (BP 0xFE)
  // BP 0xE0-0xE7 hold two register files told apart by bit 23 of the write: TEV registers
  // (PREV, C0-C2: bp[] keeps those) and konst colours K0-K3 (here, same layout).
  uint32_t konst[8];
};

// TMEM (1 MiB): TLUTs loaded by BP 0x64 / 0x65 and textures preloaded by BP 0x60-0x63.
constexpr uint32_t kTmemSize = 1u << 20;
uint8_t* tmem();
GxState& state();

struct GxStats {
  uint64_t commands = 0, draws = 0, vertices = 0, display_lists = 0, efb_copies = 0, xfb_copies = 0,
           draw_done = 0;
  uint64_t fifo_bytes = 0;  // bytes of top-level commands parsed
};
GxStats& stats();

// A draw as parsed (renderer input from Phase 6 on; capture listing now).
struct Draw {
  uint8_t primitive;  // opcode & 0xF8 (0x80 quads ... 0xB8 points)
  uint8_t vat;
  uint16_t count;
  uint32_t vertex_size;
  const uint8_t* data;  // count * vertex_size bytes (contiguous copy)
};

struct Hooks {
  uint8_t* (*mem)(uint32_t phys) = nullptr;                // guest memory by physical address
  void (*draw_done)() = nullptr;                          // BP 0x45 value 2
  void (*token)(uint16_t token, bool irq) = nullptr;      // BP 0x47 / 0x48
  void (*efb_copy)(uint32_t bp52) = nullptr;              // BP 0x52 (state already stored)
  void (*mem_read)(uint32_t phys, uint32_t size) = nullptr;  // memory the commands read
  void (*draw)(const Draw& d) = nullptr;
  void (*xf_changed)() = nullptr;                          // any XF load
  void (*tmem_changed)(uint32_t off, uint32_t size) = nullptr;
  // Each top-level command after it ran (a, b: up to two segments when the FIFO wrapped).
  void (*command)(const uint8_t* a, uint32_t na, const uint8_t* b, uint32_t nb) = nullptr;
  // Bytes the CPU has written to the GP FIFO so far (any thread; measurement only).
  uint64_t (*fifo_written)() = nullptr;
  // Cumulative ms the CP thread had nothing to parse / a game thread waited for FIFO space (any
  // thread; measurement only; unset when the GP runs synchronously in a tool).
  void (*cp_times)(double* idle_ms, double* stall_ms) = nullptr;
};
Hooks& hooks();

void core_reset();
// Runs the complete commands in [a, a+na) + [b, b+nb); returns the bytes consumed (stops before
// an incomplete command; an unknown command consumes everything, logged).
uint32_t run_commands(const uint8_t* a, uint32_t na, const uint8_t* b, uint32_t nb, uint32_t where);

// Vertex layout of a VAT under the current VCD.
struct VertexLayout {
  uint32_t size = 0;
  uint32_t n_idx = 0;
  struct Idx {
    uint8_t array, offset, bytes, elem;  // CP array 0-11, offset in vertex, 1 / 2, element bytes
  } idx[16];
};
VertexLayout vertex_layout(uint32_t vat);

// Bytes of a texture level chain in memory (format from TEX_IMAGE0, YAGCD "Texture formats").
uint32_t texture_bytes(uint32_t format, uint32_t width, uint32_t height, uint32_t levels);

}  // namespace wrc::gx
