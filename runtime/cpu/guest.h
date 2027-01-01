// Contract between recompiled guest code (generated/*.cpp) and the runtime.
// Broadway CPU state, guest memory access, and the helpers generated code calls.
// Facts: IBM "PowerPC Microprocessor Family: The Programming Environments for 32-Bit
// Microprocessors" (PEM), IBM "PowerPC 750CL RISC Microprocessor User's Manual" (750CL UM).
#pragma once
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#if defined(_MSC_VER)
#include <intrin.h>
#define WRC_FORCEINLINE __forceinline
#else
#define WRC_FORCEINLINE inline __attribute__((always_inline))
#endif

#ifndef WRC_DEV_CHECKS
#define WRC_DEV_CHECKS 1
#endif

namespace wrc {

extern uint8_t* g_membase;  // see "Guest memory"

struct PS {
  double ps0;
  double ps1;
};

struct CPU {
  uint32_t r[32];
  PS f[32];
  uint8_t crf[8];  // CR fields, bit 3 = LT, 2 = GT, 1 = EQ, 0 = SO (PEM 2.1.1)
  uint32_t lr, ctr;
  uint8_t xer_so, xer_ov, xer_ca, xer_bc;  // XER split; xer_bc = byte count (lswx / stswx)
  uint32_t fpscr;
  uint32_t gqr[8];
  uint32_t msr;
  uint32_t srr0, srr1, dar, dsisr, sprg[4];
  uint32_t hid0, hid2, hid4, wpar, dmau, dmal, l2cr, mmcr0, mmcr1, pmc[4];
  uint32_t pc;              // guest address of the current function (or instruction in trace builds)
  uint32_t reserve_addr;    // lwarx / stwcx.
  bool reserve;
  uint8_t* mem = g_membase;  // the same for every CPU; here generated code need not reload the global after a store
#if WRC_DEV_CHECKS
  uint32_t ret_stack[4096];  // shadow return stack: every blr must return where bl pointed LR
  uint32_t ret_depth;
#endif
};

using GuestFn = void (*)(CPU&);

// Parameter of generated functions. __restrict: guest stores go through char pointers, so without it
// every store made the compiler write back and reload the registers in `c`. Holds because nothing
// reaches a running thread's CPU other than through the reference handed down (interrupts are
// delivered inside safe_point(c)). noescape: callees do not keep it, so a call without `c`
// (gather_flush) leaves the registers alone.
#if defined(__clang__)
#define WRC_CPU_PARAM ::wrc::CPU& __restrict c __attribute__((noescape))
#else
#define WRC_CPU_PARAM ::wrc::CPU& c
#endif

// ---- Guest memory --------------------------------------------------------------------------
// One reservation of 4 GiB host address space; MEM1 is mapped at 0x80000000 and 0xC0000000,
// MEM2 at 0x90000000 and 0xD0000000 (same physical pages), locked cache at 0xE0000000.
// Hardware registers (0xCC000000 - 0xCFFFFFFF) are handled by the runtime.
WRC_FORCEINLINE bool is_mmio(uint32_t ea) { return (ea >> 26) == (0xCC000000u >> 26); }

uint32_t mmio_read32(CPU& c, uint32_t ea);
uint16_t mmio_read16(CPU& c, uint32_t ea);
uint8_t mmio_read8(CPU& c, uint32_t ea);
void mmio_write32(CPU& c, uint32_t ea, uint32_t v);
void mmio_write16(CPU& c, uint32_t ea, uint16_t v);
void mmio_write8(CPU& c, uint32_t ea, uint8_t v);

WRC_FORCEINLINE uint32_t bswap32(uint32_t v) { return _byteswap_ulong(v); }
WRC_FORCEINLINE uint16_t bswap16(uint16_t v) { return _byteswap_ushort(v); }
WRC_FORCEINLINE uint64_t bswap64(uint64_t v) { return _byteswap_uint64(v); }

WRC_FORCEINLINE uint8_t* host(uint32_t ea) { return g_membase + ea; }

// Write-gather pipe (0xCC008000, every GX command and vertex): bytes collect here and leave in bursts
// of 32 (gather_flush). A write that crosses the end of a burst spills into the last 4.
struct alignas(64) GatherPipe {
  uint8_t bytes[36];
  uint32_t n;
};
extern GatherPipe g_gather;
void gather_flush();
WRC_FORCEINLINE bool is_gather(uint32_t ea) { return ea - 0xCC008000u < 8; }
WRC_FORCEINLINE void gather_put(uint32_t size, uint32_t v) {
  const uint32_t be = bswap32(v << (8 * (4 - size))), n = g_gather.n;
  std::memcpy(g_gather.bytes + n, &be, 4);
  g_gather.n = n + size;
  if (n + size >= 32) [[unlikely]]
    gather_flush();
}
// Inline only where the compiler knows the address (nearly all GX code): no code for other stores.
#if defined(__clang__)
#define WRC_TO_GATHER(ea) (__builtin_constant_p(ea) && is_gather(ea))
#else
#define WRC_TO_GATHER(ea) false
#endif

WRC_FORCEINLINE uint8_t* host(CPU& c, uint32_t ea) { return c.mem + ea; }

WRC_FORCEINLINE uint32_t rd32(CPU& c, uint32_t ea) {
  if (is_mmio(ea)) return mmio_read32(c, ea);
  uint32_t v;
  std::memcpy(&v, host(c, ea), 4);
  return bswap32(v);
}
WRC_FORCEINLINE uint16_t rd16(CPU& c, uint32_t ea) {
  if (is_mmio(ea)) return mmio_read16(c, ea);
  uint16_t v;
  std::memcpy(&v, host(c, ea), 2);
  return bswap16(v);
}
WRC_FORCEINLINE uint8_t rd8(CPU& c, uint32_t ea) {
  if (is_mmio(ea)) return mmio_read8(c, ea);
  return *host(c, ea);
}
WRC_FORCEINLINE uint64_t rd64(CPU& c, uint32_t ea) {
  if (is_mmio(ea)) return (uint64_t(mmio_read32(c, ea)) << 32) | mmio_read32(c, ea + 4);
  uint64_t v;
  std::memcpy(&v, host(c, ea), 8);
  return bswap64(v);
}
WRC_FORCEINLINE void wr32(CPU& c, uint32_t ea, uint32_t v) {
  if (is_mmio(ea)) return WRC_TO_GATHER(ea) ? gather_put(4, v) : mmio_write32(c, ea, v);
  v = bswap32(v);
  std::memcpy(host(c, ea), &v, 4);
}
WRC_FORCEINLINE void wr16(CPU& c, uint32_t ea, uint16_t v) {
  if (is_mmio(ea)) return WRC_TO_GATHER(ea) ? gather_put(2, v) : mmio_write16(c, ea, v);
  v = bswap16(v);
  std::memcpy(host(c, ea), &v, 2);
}
WRC_FORCEINLINE void wr8(CPU& c, uint32_t ea, uint8_t v) {
  if (is_mmio(ea)) return WRC_TO_GATHER(ea) ? gather_put(1, v) : mmio_write8(c, ea, v);
  *host(c, ea) = v;
}
WRC_FORCEINLINE void wr64(CPU& c, uint32_t ea, uint64_t v) {
  if (is_mmio(ea)) {
    mmio_write32(c, ea, uint32_t(v >> 32));
    mmio_write32(c, ea + 4, uint32_t(v));
    return;
  }
  v = bswap64(v);
  std::memcpy(host(c, ea), &v, 8);
}

// ---- Condition register --------------------------------------------------------------------
WRC_FORCEINLINE bool crbit(const CPU& c, uint32_t bi) { return (c.crf[bi >> 2] >> (3 - (bi & 3))) & 1; }
WRC_FORCEINLINE void set_crbit(CPU& c, uint32_t bi, bool v) {
  uint8_t m = uint8_t(1u << (3 - (bi & 3)));
  c.crf[bi >> 2] = uint8_t(v ? (c.crf[bi >> 2] | m) : (c.crf[bi >> 2] & ~m));
}
WRC_FORCEINLINE void cmp_s(CPU& c, int f, int32_t a, int32_t b) {
  c.crf[f] = uint8_t((a < b ? 8 : a > b ? 4 : 2) | c.xer_so);
}
WRC_FORCEINLINE void cmp_u(CPU& c, int f, uint32_t a, uint32_t b) {
  c.crf[f] = uint8_t((a < b ? 8 : a > b ? 4 : 2) | c.xer_so);
}
WRC_FORCEINLINE void rc0(CPU& c, uint32_t v) { cmp_s(c, 0, int32_t(v), 0); }
WRC_FORCEINLINE uint32_t get_cr(const CPU& c) {
  uint32_t v = 0;
  for (int i = 0; i < 8; ++i) v |= uint32_t(c.crf[i] & 15) << (28 - 4 * i);
  return v;
}
WRC_FORCEINLINE void set_cr_masked(CPU& c, uint32_t v, uint32_t fxm) {
  for (int i = 0; i < 8; ++i)
    if (fxm & (0x80u >> i)) c.crf[i] = uint8_t((v >> (28 - 4 * i)) & 15);
}
WRC_FORCEINLINE uint32_t get_xer(const CPU& c) {
  return (uint32_t(c.xer_so) << 31) | (uint32_t(c.xer_ov) << 30) | (uint32_t(c.xer_ca) << 29) | c.xer_bc;
}
WRC_FORCEINLINE void set_xer(CPU& c, uint32_t v) {
  c.xer_so = (v >> 31) & 1;
  c.xer_ov = (v >> 30) & 1;
  c.xer_ca = (v >> 29) & 1;
  c.xer_bc = v & 0x7F;
}

// ---- Integer helpers ------------------------------------------------------------------------
WRC_FORCEINLINE uint32_t rotl(uint32_t v, uint32_t n) { return _rotl(v, int(n & 31)); }
// MASK(mb, me) with wrap-around when mb > me (PEM 4.2.1.4).
WRC_FORCEINLINE constexpr uint32_t mask(uint32_t mb, uint32_t me) {
  uint32_t a = 0xFFFFFFFFu >> mb, b = me == 31 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (me + 1));
  return mb <= me ? (a & b) : (a | b);
}
WRC_FORCEINLINE uint32_t cntlzw(uint32_t v) { return v ? uint32_t(__lzcnt(v)) : 32; }
WRC_FORCEINLINE void set_ov(CPU& c, bool ov) {
  c.xer_ov = ov;
  c.xer_so |= uint8_t(ov);
}
// Add with carry in/out; sets XER[CA].
WRC_FORCEINLINE uint32_t addc(CPU& c, uint32_t a, uint32_t b, uint32_t cin) {
  uint64_t s = uint64_t(a) + b + cin;
  c.xer_ca = uint8_t(s >> 32);
  return uint32_t(s);
}
WRC_FORCEINLINE bool add_ov(uint32_t a, uint32_t b, uint32_t r) { return ((a ^ r) & (b ^ r)) >> 31; }
// divw / divwu by zero and 0x80000000 / -1: rD is undefined in PEM; Broadway returns
// 0xFFFFFFFF for a negative dividend and 0 otherwise (divw), 0 (divwu)
// (behaviour documented in Dolphin's interpreter notes; verified in differential tests).
WRC_FORCEINLINE uint32_t divw(CPU& c, uint32_t a, uint32_t b, bool oe) {
  int32_t sa = int32_t(a), sb = int32_t(b);
  bool bad = sb == 0 || (a == 0x80000000u && sb == -1);
  if (oe) set_ov(c, bad);
  if (bad) return sa < 0 ? 0xFFFFFFFFu : 0u;
  return uint32_t(sa / sb);
}
WRC_FORCEINLINE uint32_t divwu(CPU& c, uint32_t a, uint32_t b, bool oe) {
  if (oe) set_ov(c, b == 0);
  return b ? a / b : 0u;
}
WRC_FORCEINLINE uint32_t sraw(CPU& c, uint32_t s, uint32_t sh) {
  int32_t v = int32_t(s);
  if (sh & 0x20) {
    c.xer_ca = uint8_t(v < 0);
    return v < 0 ? 0xFFFFFFFFu : 0u;
  }
  sh &= 31;
  c.xer_ca = uint8_t(v < 0 && sh && (s << (32 - sh)) != 0);
  return uint32_t(v >> sh);
}

// ---- Floating point -------------------------------------------------------------------------
WRC_FORCEINLINE uint64_t dbits(double d) {
  uint64_t u;
  std::memcpy(&u, &d, 8);
  return u;
}
WRC_FORCEINLINE double bitsd(uint64_t u) {
  double d;
  std::memcpy(&d, &u, 8);
  return d;
}
WRC_FORCEINLINE uint32_t fbits(float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  return u;
}
WRC_FORCEINLINE float bitsf(uint32_t u) {
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}
// Single -> double register format as lfs does it, bit for bit (PEM 4.6.2 "Floating-Point
// Load Instructions"): no quieting of SNaN, denormals normalised exactly.
uint64_t single_to_double_bits(uint32_t s);
// Double -> single as stfs does it (PEM 4.6.3, "Floating-Point Store Instructions"):
// exponent in single range: bits moved; denormal range: shifted; otherwise truncated bits.
uint32_t double_to_single_bits(uint64_t d);

// The common cases inline (they were calls, several per cent of the game thread); the rest above.
WRC_FORCEINLINE double lfs_value(uint32_t s) {
  const uint32_t e = s & 0x7F800000u;
  if ((e != 0 && e != 0x7F800000u) || (s << 1) == 0) [[likely]]
    return double(bitsf(s));  // normal or zero: the conversion is exact in every mode
  return bitsd(single_to_double_bits(s));
}
WRC_FORCEINLINE uint32_t stfs_value(double d) {
  const uint64_t u = dbits(d);
  if ((uint32_t(u >> 52) & 0x7FF) > 896 || (u << 1) == 0) [[likely]]
    return uint32_t((u >> 32) & 0xC0000000u) | uint32_t((u >> 29) & 0x3FFFFFFFu);
  return double_to_single_bits(u);
}

// Round a double result to single precision (single-precision arithmetic results).
WRC_FORCEINLINE double round_single(double d) { return double(float(d)); }

// NaN results the PowerPC way (PEM 3.3.6.1 / Dolphin-checked): an input NaN wins in the order
// frA, frB, frC and is returned quieted; an invalid operation without NaN inputs (inf - inf,
// 0 * inf, 0 / 0, ...) gives the default QNaN 0x7FF8000000000000 (x86 would give 0xFFF8...).
double nan_result(double a, double b, double c);
WRC_FORCEINLINE double fixnan(double r, double a, double b, double c) {
  if (r != r) [[unlikely]]
    return nan_result(a, b, c);
  return r;
}
// fnmadd / fnmsub: negate the result unless it is a NaN (PEM: "QNaNs propagate with no effect
// on their sign bit").
WRC_FORCEINLINE double fneg_result(double r, double a, double b, double c) {
  if (r != r) [[unlikely]]
    return nan_result(a, b, c);
  return -r;
}

// Broadway single-precision multiply uses frC rounded to 25 bits of mantissa (750CL UM 12.x;
// behaviour also documented by Dolphin). Applied to the c operand of fmuls / fmadds family
// and the paired-single multiplies.
double force25_special(double c);  // zero, denormal, Inf, NaN
WRC_FORCEINLINE double force25(double c) {
  uint64_t u = dbits(c);
  const uint32_t e = uint32_t(u >> 52) & 0x7FF;
  if (e == 0 || e == 0x7FF) [[unlikely]]
    return force25_special(c);
  u = (u & 0xFFFFFFFFF8000000ull) + (u & 0x0000000008000000ull);
  return bitsd(u);
}
// a * c + b rounded once to single precision (fmadds family, ps_madd family). Fast path: when the
// product is exact in double (always for single inputs), two-sum gives the exact error of the
// sum and round-to-odd makes the final double -> single conversion a single correct rounding
// (double has more than 2 * 24 + 2 bits). Otherwise fma_single_slow.
double fma_single_slow(double a, double c, double b);
WRC_FORCEINLINE bool finite_bits(double d) { return (dbits(d) & 0x7FF0000000000000ull) != 0x7FF0000000000000ull; }
WRC_FORCEINLINE double fma_single(double a, double c, double b) {
  const double p = a * c;
  if (!(std::fma(a, c, -p) == 0.0 && finite_bits(p))) [[unlikely]]
    return fma_single_slow(a, c, b);
  const double s = p + b;
  if (!finite_bits(s)) [[unlikely]]
    return round_single(s);
  const double bb = s - p;
  const double err = (p - (s - bb)) + (b - bb);
  if (err == 0.0) return round_single(s);
  uint64_t u = dbits(s);
  if ((err > 0) != (s > 0)) u -= 1;  // exact |x| < |s|: step toward zero (truncation)
  return round_single(bitsd(u | 1));  // sticky bit
}

// Estimates with Broadway's precision.
double fres_estimate(double b);
double frsqrte_estimate(double b);

// PEM fcmpu / fcmpo: returns CR field bits (FL=8, FG=4, FE=2, FU=1) and updates FPSCR[FPCC] (bits 16-19).
WRC_FORCEINLINE uint8_t fcmp(CPU& c, double a, double b, bool ordered) {
  (void)ordered;  // VXSNAN / VXVC exception bits are not tracked
  uint8_t r = (a != a || b != b) ? 1 : a < b ? 8 : a > b ? 4 : 2;
  c.fpscr = (c.fpscr & ~0x0000F000u) | (uint32_t(r) << 12);
  return r;
}
// fctiw / fctiwz: saturating conversion, result bits as stored in an FPR.
uint64_t fctiw(CPU& c, double b, bool truncate);
// FPSCR writes (rounding mode, NI): the runtime updates the host MXCSR.
void fpscr_changed(CPU& c);
WRC_FORCEINLINE void fpscr_cr1(CPU& c) { c.crf[1] = uint8_t(c.fpscr >> 28); }

// Paired-single quantized load / store (750CL UM 12.4: GQR type and scale).
// Types 0-3 are plain floats, by far the most common; the integer types are calls.
void psq_load_quantized(CPU& c, uint32_t frd, uint32_t ea, uint32_t w, uint32_t gqr);
void psq_store_quantized(CPU& c, uint32_t frs, uint32_t ea, uint32_t w, uint32_t gqr);
WRC_FORCEINLINE void psq_load(CPU& c, uint32_t frd, uint32_t ea, uint32_t w, uint32_t gqr) {
  if (c.gqr[gqr] & 0x00040000u) return psq_load_quantized(c, frd, ea, w, gqr);
  const double v0 = lfs_value(rd32(c, ea));
  const double v1 = w ? 1.0 : lfs_value(rd32(c, ea + 4));
  c.f[frd].ps0 = v0;
  c.f[frd].ps1 = v1;
}
WRC_FORCEINLINE uint32_t psq_single(double d) {
  const uint32_t s = stfs_value(d);
  return (s & 0x7F800000u) == 0 ? s & 0x80000000u : s;  // denormals flushed to zero (Dolphin-checked)
}
WRC_FORCEINLINE void psq_store(CPU& c, uint32_t frs, uint32_t ea, uint32_t w, uint32_t gqr) {
  if (c.gqr[gqr] & 0x00000004u) return psq_store_quantized(c, frs, ea, w, gqr);
  const double v0 = c.f[frs].ps0, v1 = c.f[frs].ps1;
  wr32(c, ea, psq_single(v0));
  if (!w) wr32(c, ea + 4, psq_single(v1));
}

// ---- System ---------------------------------------------------------------------------------
void mtspr(CPU& c, uint32_t spr, uint32_t v);
uint32_t mfspr(CPU& c, uint32_t spr);
uint32_t mftb(CPU& c, uint32_t tbr);
void mtmsr(CPU& c, uint32_t v);  // MSR[EE] 0 -> 1 is a safe point for pending interrupts
void sc(CPU& c, uint32_t pc);
void rfi(CPU& c, uint32_t pc);
void trap(CPU& c, uint32_t pc);
void dcbz(CPU& c, uint32_t ea);
void dcbz_l(CPU& c, uint32_t ea);
void icbi(CPU& c, uint32_t ea);
void invalid_insn(CPU& c, uint32_t pc, uint32_t word);

// ---- Interrupt safe points -------------------------------------------------------------------
// Non-zero while an interrupt or decrementer event may be deliverable. Devices set it from host
// threads; generated code polls it at loop back-edges (docs/RUNTIME.md). 1 = something new (a
// deadline passed, a device raised a line); 2 = only an interrupt already seen that waits for
// MSR[EE]: with EE off safe_point returns at once.
extern std::atomic<uint32_t> g_irq_pending;
void safe_point(CPU& c);
// Function-entry trace (dev tool): generated functions start with WRC_FN_ENTRY; it is empty unless
// the guest code is built with WRC_TRACE_ENTRY=1 (CMake option), then WRC_TRACE_FUNCS=addr,...
// logs the first calls of those functions with their caller (runtime/cpu/dispatch.cpp).
#if WRC_TRACE_ENTRY
extern const uint8_t* g_trace_bits;  // one bit per instruction word of 0x80000000-0x81800000 (in namespace wrc)
void trace_entry(CPU& c, uint32_t addr);
#define WRC_FN_ENTRY(c, a) \
  do { \
    if (::wrc::g_trace_bits && ((::wrc::g_trace_bits[((a) - 0x80000000u) >> 5] >> (((a) >> 2) & 7)) & 1)) \
      ::wrc::trace_entry(c, a); \
  } while (0)
#else
#define WRC_FN_ENTRY(c, a) ((void)0)
#endif

#define WRC_POLL(c)                                                           do {                                                                          if (::wrc::g_irq_pending.load(std::memory_order_relaxed)) [[unlikely]]       ::wrc::safe_point(c);                                                   } while (0)

// ---- Control flow ----------------------------------------------------------------------------
// Indirect call / jump through the dispatcher. Unknown targets fail loudly with the address.
void dispatch(CPU& c, uint32_t target);
GuestFn lookup(uint32_t target);
[[noreturn]] void unresolved_switch(CPU& c, uint32_t pc, uint32_t target);
#if WRC_DEV_CHECKS
[[noreturn]] void bad_return(CPU& c, uint32_t pc);
WRC_FORCEINLINE void push_ret(CPU& c, uint32_t ret) {
  if (c.ret_depth < 4096) c.ret_stack[c.ret_depth] = ret;
  ++c.ret_depth;
}
WRC_FORCEINLINE void check_ret(CPU& c, uint32_t pc) {
  if (c.ret_depth == 0 || (c.ret_depth <= 4096 && c.ret_stack[c.ret_depth - 1] != c.lr)) bad_return(c, pc);
  --c.ret_depth;
}
#define WRC_CALL(c, ret, fn) (::wrc::push_ret(c, ret), fn(c))
#define WRC_RET(c, pc) do { ::wrc::check_ret(c, pc); return; } while (0)
#else
#define WRC_CALL(c, ret, fn) (fn(c))
#define WRC_RET(c, pc) return
#endif

}  // namespace wrc
