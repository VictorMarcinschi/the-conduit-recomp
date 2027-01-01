// Instruction semantics test driver: runs recompiled test functions on input states and prints
// the resulting state. Input lines (vectors.txt):  <fn hex> key=hexvalue ...
//   keys: r0..r31, f0..f31 (ps0 bits), g0..g31 (ps1 bits), cr, xer, fpscr, ctr, lr, q0..q7 (GQR),
//         m<offset> (32-bit word in the scratch area at 0x80100000)
// Output lines: <case index> r0=.. ... (all GPRs, FPR bits both lanes, cr, xer, fpscr, ctr, scratch)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/log.h"
#include "core/memory.h"
#include "cpu/guest.h"

using namespace wrc;

static constexpr uint32_t kScratch = 0x80100000u;
static constexpr uint32_t kScratchWords = 32;

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: ppc_semantics <vectors.txt> <results.txt>\n");
    return 2;
  }
  log_init(nullptr);
  const char* err = nullptr;
  if (!memory_init(&err)) {
    std::fprintf(stderr, "memory: %s\n", err);
    return 1;
  }
  FILE* in = std::fopen(argv[1], "r");
  FILE* out = std::fopen(argv[2], "w");
  if (!in || !out) return 1;
  static CPU c;
  char line[8192];
  int index = 0;
  while (std::fgets(line, sizeof line, in)) {
    std::memset(static_cast<void*>(&c), 0, sizeof c);
    c.mem = g_membase;
    for (uint32_t i = 0; i < kScratchWords; ++i) wr32(c, kScratch + 4 * i, 0);
    char* tok = std::strtok(line, " \n");
    if (!tok) continue;
    uint32_t fn = uint32_t(std::strtoul(tok, nullptr, 16));
    while ((tok = std::strtok(nullptr, " \n"))) {
      char* eq = std::strchr(tok, '=');
      if (!eq) continue;
      *eq = 0;
      uint64_t v = std::strtoull(eq + 1, nullptr, 16);
      std::string k = tok;
      int n = k.size() > 1 ? std::atoi(k.c_str() + 1) : 0;
      if (k == "cr") set_cr_masked(c, uint32_t(v), 0xFF);
      else if (k == "xer") set_xer(c, uint32_t(v));
      else if (k == "fpscr") c.fpscr = uint32_t(v);
      else if (k == "ctr") c.ctr = uint32_t(v);
      else if (k == "lr") c.lr = uint32_t(v);
      else if (k[0] == 'r') c.r[n] = uint32_t(v);
      else if (k[0] == 'f') c.f[n].ps0 = bitsd(v);
      else if (k[0] == 'g') c.f[n].ps1 = bitsd(v);
      else if (k[0] == 'q') c.gqr[n] = uint32_t(v);
      else if (k[0] == 'm') wr32(c, kScratch + uint32_t(n), uint32_t(v));
    }
    fpscr_changed(c);
    GuestFn f = lookup(fn);
    if (!f) {
      std::fprintf(stderr, "no function at %08x\n", fn);
      return 1;
    }
    c.lr = 0xDEAD0000u;
#if WRC_DEV_CHECKS
    push_ret(c, c.lr);
#endif
    f(c);
    std::fprintf(out, "%d", index++);
    for (int i = 0; i < 32; ++i) std::fprintf(out, " r%d=%08x", i, c.r[i]);
    for (int i = 0; i < 32; ++i) std::fprintf(out, " f%d=%016llx g%d=%016llx", i, (unsigned long long)dbits(c.f[i].ps0), i,
                                              (unsigned long long)dbits(c.f[i].ps1));
    std::fprintf(out, " cr=%08x xer=%08x fpscr=%08x ctr=%08x", get_cr(c), get_xer(c), c.fpscr, c.ctr);
    for (uint32_t i = 0; i < kScratchWords; ++i) std::fprintf(out, " m%u=%08x", 4 * i, rd32(c, kScratch + 4 * i));
    std::fprintf(out, "\n");
  }
  std::fclose(out);
  return 0;
}
