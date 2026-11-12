// OSReport / OSPanic / OSFatal into the runtime log, with a printf over PowerPC EABI varargs.
#include <cstdarg>
#include <cstring>
#include <cstdio>
#include <string>

#include "core/log.h"
#include "cpu/guest.h"

namespace wrc {
namespace {
// Variadic arguments as a caller passes them (PowerPC EABI): integers in r3..r10, doubles in
// f1..f8, the rest in the parameter save area at r1 + 8.
struct VarArgs {
  CPU& c;
  uint32_t gpr, fpr, stack;
  VarArgs(CPU& cpu, uint32_t first_gpr) : c(cpu), gpr(first_gpr), fpr(1), stack(cpu.r[1] + 8) {}
  uint32_t next32() {
    if (gpr <= 10) return c.r[gpr++];
    uint32_t v = rd32(c, stack);
    stack += 4;
    return v;
  }
  uint64_t next64() {
    if (!(gpr & 1)) ++gpr;  // 64-bit pairs start at an odd register (r3:r4, r5:r6, ...)
    if (gpr <= 9) {
      uint64_t v = (uint64_t(c.r[gpr]) << 32) | c.r[gpr + 1];
      gpr += 2;
      return v;
    }
    gpr = 11;
    stack = (stack + 7) & ~7u;
    uint64_t v = rd64(c, stack);
    stack += 8;
    return v;
  }
  double nextd() {
    if (fpr <= 8) return c.f[fpr++].ps0;
    stack = (stack + 7) & ~7u;
    double v = bitsd(rd64(c, stack));
    stack += 8;
    return v;
  }
};

std::string guest_string(CPU& c, uint32_t a, size_t max = 512) {
  std::string s;
  if (!a) return "(null)";
  for (size_t i = 0; i < max; ++i) {
    char ch = char(rd8(c, a + uint32_t(i)));
    if (!ch) break;
    s += ch;
  }
  return s;
}

std::string guest_printf(CPU& c, uint32_t fmt, VarArgs& va) {
  std::string f = guest_string(c, fmt, 4096), out;
  for (size_t i = 0; i < f.size(); ++i) {
    if (f[i] != '%') {
      out += f[i];
      continue;
    }
    size_t j = i + 1;
    std::string spec = "%";
    while (j < f.size() && std::strchr("-+ #0123456789.*", f[j])) {
      if (f[j] == '*') spec += std::to_string(int32_t(va.next32()));
      else spec += f[j];
      ++j;
    }
    int lmod = 0;  // 1 = l, 2 = ll, 3 = h / hh
    while (j < f.size() && std::strchr("hlLqjzt", f[j])) {
      if (f[j] == 'l') lmod = lmod == 1 ? 2 : 1;
      else if (f[j] == 'L' || f[j] == 'q') lmod = 2;
      ++j;
    }
    if (j >= f.size()) break;
    char conv = f[j];
    char buf[512];
    switch (conv) {
      case 'd': case 'i':
        if (lmod == 2) std::snprintf(buf, sizeof buf, (spec + "lld").c_str(), (long long)va.next64());
        else std::snprintf(buf, sizeof buf, (spec + "d").c_str(), int32_t(va.next32()));
        break;
      case 'u': case 'x': case 'X': case 'o':
        if (lmod == 2) std::snprintf(buf, sizeof buf, (spec + "ll" + conv).c_str(), (unsigned long long)va.next64());
        else std::snprintf(buf, sizeof buf, (spec + conv).c_str(), va.next32());
        break;
      case 'c': std::snprintf(buf, sizeof buf, (spec + "c").c_str(), int(va.next32())); break;
      case 's': std::snprintf(buf, sizeof buf, (spec + "s").c_str(), guest_string(c, va.next32()).c_str()); break;
      case 'p': std::snprintf(buf, sizeof buf, "0x%08X", va.next32()); break;
      case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A':
        std::snprintf(buf, sizeof buf, (spec + conv).c_str(), va.nextd());
        break;
      case '%': std::snprintf(buf, sizeof buf, "%%"); break;
      case 'n': va.next32(); buf[0] = 0; break;
      default: std::snprintf(buf, sizeof buf, "%%%c", conv); break;
    }
    out += buf;
    i = j;
  }
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
  return out;
}
}  // namespace

namespace hle {
// void OSReport(const char* fmt, ...)
void OSReport(CPU& c) {
  VarArgs va(c, 4);
  log_write(LogLevel::Info, "[OSReport] %s", guest_printf(c, c.r[3], va).c_str());
}
// int printf(const char* fmt, ...) (MSL, 0x80178C30 in RCJP8P): the engine's own debug prints go
// to stdout, whose console write does nothing on a retail console; here they go to the log.
void msl_printf(CPU& c) {
  VarArgs va(c, 4);
  std::string s = guest_printf(c, c.r[3], va);
  log_write(LogLevel::Info, "[printf] %s", s.c_str());
  c.r[3] = uint32_t(s.size());
}
// void OSPanic(const char* file, int line, const char* fmt, ...)
void OSPanic(CPU& c) {
  VarArgs va(c, 6);
  std::string msg = guest_printf(c, c.r[5], va);
  fatal("[OSPanic] %s:%d: %s (LR 0x%08X)", guest_string(c, c.r[3]).c_str(), int32_t(c.r[4]), msg.c_str(), c.lr);
}
// void OSFatal(GXColor fg, GXColor bg, const char* msg)
void OSFatal(CPU& c) { fatal("[OSFatal] %s (LR 0x%08X)", guest_string(c, c.r[5], 2048).c_str(), c.lr); }
}  // namespace hle

}  // namespace wrc
