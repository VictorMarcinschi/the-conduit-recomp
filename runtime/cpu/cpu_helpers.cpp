// Floating-point and paired-single helpers called by generated code.
// Sources: PEM = IBM "PowerPC Microprocessor Family: The Programming Environments for 32-Bit
// Microprocessors"; 750CL UM = IBM "PowerPC 750CL RISC Microprocessor User's Manual".
#include <xmmintrin.h>

#include <cmath>
#include <initializer_list>
#include <limits>

#include "core/log.h"
#include "cpu/guest.h"

namespace wrc {

// PEM 4.6.2, "Floating-point load instructions": single -> double register format.
uint64_t single_to_double_bits(uint32_t s) {
  uint64_t sign = uint64_t(s >> 31) << 63;
  uint32_t exp = (s >> 23) & 0xFF, frac = s & 0x7FFFFF;
  if (exp > 0 && exp < 255) return sign | (uint64_t(exp - 127 + 1023) << 52) | (uint64_t(frac) << 29);
  if (exp == 255) return sign | (0x7FFull << 52) | (uint64_t(frac) << 29);  // Inf / NaN, payload kept
  if (frac == 0) return sign;                                             // zero
  // Denormal: normalise.
  int e = -126;
  while (!(frac & 0x800000)) {
    frac <<= 1;
    --e;
  }
  frac &= 0x7FFFFF;
  return sign | (uint64_t(e + 1023) << 52) | (uint64_t(frac) << 29);
}

// PEM 4.6.3, "Floating-point store instructions": double register -> single.
uint32_t double_to_single_bits(uint64_t d) {
  uint32_t exp = uint32_t(d >> 52) & 0x7FF;
  if (exp > 896 || (d & 0x7FFFFFFFFFFFFFFFull) == 0)
    return uint32_t((d >> 32) & 0xC0000000u) | uint32_t((d >> 29) & 0x3FFFFFFFu);
  if (exp >= 874) {  // denormalisation required
    uint32_t sign = uint32_t(d >> 63) << 31;
    int e = int(exp) - 1023;
    uint64_t frac = (d & 0x000FFFFFFFFFFFFFull) | 0x0010000000000000ull;  // 1.f in 53 bits
    while (e < -126) {
      frac >>= 1;
      ++e;
    }
    return sign | uint32_t((frac >> 29) & 0x7FFFFF);  // exponent field 0
  }
  // Exponent below single denormal range: PEM leaves the result undefined; same bit move.
  return uint32_t((d >> 32) & 0xC0000000u) | uint32_t((d >> 29) & 0x3FFFFFFFu);
}

double nan_result(double a, double b, double c) {
  for (double x : {a, b, c})
    if (x != x) return bitsd(dbits(x) | 0x0008000000000000ull);  // quiet the input NaN
  return bitsd(0x7FF8000000000000ull);
}

// Broadway rounds frC to 25 significant bits for single-precision multiplies (round half up at
// bit 27 of the double; behaviour documented in Dolphin's notes, checked by differential tests).
double force25(double c) {
  uint64_t u = dbits(c);
  uint32_t e = uint32_t(u >> 52) & 0x7FF;
  if (e == 0x7FF) return c;  // keep Inf / NaN
  if (e == 0) {
    // Denormal: 25 *significant* bits, counted from the leading one (Dolphin-checked:
    // 0x0000000000000001 stays as it is).
    uint64_t m = u & ((1ull << 52) - 1);
    if (!m) return c;
    int sig = 64 - int(__lzcnt64(m));
    if (sig <= 25) return c;
    int drop = sig - 25;
    uint64_t half = 1ull << (drop - 1);
    m = (m & ~((1ull << drop) - 1)) + (m & half ? (1ull << drop) : 0);
    return bitsd((u & 0x8000000000000000ull) | m);  // a carry into bit 52 is the right normal
  }
  u = (u & 0xFFFFFFFFF8000000ull) + (u & 0x0000000008000000ull);
  return bitsd(u);
}

// a * c + b rounded once to single precision (PowerPC fused single ops). Fast path: when the
// product is exact in double (always for single inputs), two-sum gives the exact error of the
// sum and round-to-odd makes the final double -> single conversion a single correct rounding
// (double has more than 2 * 24 + 2 bits). Otherwise: fma in round-toward-zero, inexact -> odd.
double fma_single(double a, double c, double b) {
  double p = a * c;
  if (std::fma(a, c, -p) == 0.0 && std::isfinite(p)) {
    double s = p + b;
    if (!std::isfinite(s)) return round_single(s);
    double bb = s - p;
    double err = (p - (s - bb)) + (b - bb);
    if (err == 0.0) return round_single(s);
    uint64_t u = dbits(s);
    if ((err > 0) != (s > 0)) u -= 1;  // exact |x| < |s|: step toward zero (truncation)
    return round_single(bitsd(u | 1));  // sticky bit
  }
  unsigned old = _mm_getcsr();
  _mm_setcsr((old & ~(_MM_ROUND_MASK | _MM_EXCEPT_MASK)) | _MM_ROUND_TOWARD_ZERO);
  volatile double r = std::fma(a, c, b);
  unsigned flags = _mm_getcsr();
  _mm_setcsr(old);
  double rr = r;
  if ((flags & _MM_EXCEPT_INEXACT) && std::isfinite(rr) && rr != 0.0) rr = bitsd(dbits(rr) | 1);
  return round_single(rr);
}

// ---- Broadway reciprocal estimates ---------------------------------------------------------
// Tables and rules recovered black-box from Dolphin's interpreter outputs (tests/ppc/estimates.py,
// sweeps in tests/ppc/dolphin_run.py); no Dolphin code used. fres: 32 bins by mantissa bits
// 51..47, single mantissa = base - (step * interp + 1) / 2 with interp = bits 46..37.
// frsqrte: 16 bins by bits 51..48 per exponent parity, mantissa (2^-26 units) = base - step *
// interp with interp = bits 47..37.
namespace {
constexpr uint32_t kFresBase[32] = {
    0x7ff800, 0x783800, 0x70ea00, 0x6a0800, 0x638800, 0x5d6200, 0x579000, 0x520800, 0x4cc800, 0x47ca00, 0x430800,
    0x3e8000, 0x3a2c00, 0x360800, 0x321400, 0x2e4a00, 0x2aa800, 0x272c00, 0x23d600, 0x209e00, 0x1d8800, 0x1a9000,
    0x17ae00, 0x14f800, 0x124400, 0x0fbe00, 0x0d3800, 0x0ade00, 0x088400, 0x065000, 0x041c00, 0x020c00};
constexpr uint32_t kFresDec[32] = {0x3e1, 0x3a7, 0x371, 0x340, 0x313, 0x2ea, 0x2c4, 0x2a0, 0x27f, 0x261, 0x245,
                                   0x22a, 0x212, 0x1fb, 0x1e5, 0x1d1, 0x1be, 0x1ac, 0x19b, 0x18b, 0x17c, 0x16e,
                                   0x15b, 0x15b, 0x143, 0x143, 0x12d, 0x12d, 0x11a, 0x11a, 0x108, 0x106};
constexpr uint32_t kRsqBase[2][16] = {
    {0x3ffa000, 0x3c29000, 0x38aa000, 0x3572000, 0x3279000, 0x2fb7000, 0x2d26000, 0x2ac0000, 0x2881000, 0x2665000,
     0x2468000, 0x2287000, 0x20c1000, 0x1f12000, 0x1d79000, 0x1bf4000},
    {0x1a7e800, 0x17cb800, 0x1552800, 0x130c000, 0x10f2000, 0x0eff000, 0x0d2e000, 0x0b7c000, 0x09e5000, 0x0867000,
     0x06ff000, 0x05ab800, 0x046a000, 0x0339800, 0x0218800, 0x0105800}};
constexpr uint32_t kRsqDec[2][16] = {
    {1956, 1792, 1648, 1522, 1412, 1316, 1228, 1150, 1082, 1018, 962, 910, 862, 818, 778, 742},
    {1384, 1267, 1165, 1077, 999, 930, 869, 814, 764, 720, 680, 643, 609, 579, 550, 523}};
constexpr uint64_t kM52 = (1ull << 52) - 1;

// Normalise a denormal double: returns the unbiased exponent and the 52-bit fraction.
void normalise(uint64_t b, int* u, uint64_t* m) {
  int e = int((b >> 52) & 0x7FF);
  uint64_t f = b & kM52;
  if (e == 0) {
    while (!(f & (1ull << 52))) {
      f <<= 1;
      --e;
    }
    f &= kM52;
    ++e;
  }
  *u = e - 1023;
  *m = f;
}
}  // namespace

double fres_estimate(double x) {
  uint64_t b = dbits(x), sign = b & 0x8000000000000000ull;
  uint32_t e = uint32_t(b >> 52) & 0x7FF;
  if (e == 0x7FF) return bitsd((b & kM52) ? (b | 0x0008000000000000ull) : sign);  // NaN quieted, 1/inf = 0
  if ((b & ~0x8000000000000000ull) == 0) return bitsd(sign | 0x7FF0000000000000ull);
  int u;
  uint64_t m;
  normalise(b, &u, &m);
  if (u < -128) return bitsd(sign | 0x47EFFFFFE0000000ull);  // see tests/ppc/estimates.py (overflow)
  int re = 1023 - 1 - u;
  if (re < 1023 - 126) return bitsd(sign);  // below the single normal range: signed zero
  uint32_t i = uint32_t(m >> 47), interp = uint32_t(m >> 37) & 0x3FF;
  uint64_t mant = kFresBase[i] - (kFresDec[i] * interp + 1) / 2;
  return bitsd(sign | (uint64_t(re) << 52) | (mant << 29));
}

double frsqrte_estimate(double x) {
  uint64_t b = dbits(x);
  bool neg = b >> 63;
  uint32_t e = uint32_t(b >> 52) & 0x7FF;
  if (e == 0x7FF) {
    if (b & kM52) return bitsd(b | 0x0008000000000000ull);
    return bitsd(neg ? 0x7FF8000000000000ull : 0);  // 1/sqrt(+inf) = 0, -inf invalid
  }
  if ((b & ~0x8000000000000000ull) == 0) return bitsd((b & 0x8000000000000000ull) | 0x7FF0000000000000ull);
  if (neg) return bitsd(0x7FF8000000000000ull);
  int u;
  uint64_t m;
  normalise(b, &u, &m);
  uint32_t p = uint32_t(u) & 1, i = uint32_t(m >> 48), interp = uint32_t(m >> 37) & 0x7FF;
  uint64_t mant = kRsqBase[p][i] - uint64_t(kRsqDec[p][i]) * interp;
  int re = 1023 - ((u + 2) >> 1);  // arithmetic shift: floor
  return bitsd((uint64_t(re) << 52) | (mant << 26));
}

// PEM fcmpu / fcmpo: CR field FL / FG / FE / FU, also FPSCR[FPCC] (bits 16-19).
uint8_t fcmp(CPU& c, double a, double b, bool ordered) {
  (void)ordered;  // VXSNAN / VXVC exception bits are not tracked
  uint8_t r = (std::isnan(a) || std::isnan(b)) ? 1 : a < b ? 8 : a > b ? 4 : 2;
  c.fpscr = (c.fpscr & ~0x0000F000u) | (uint32_t(r) << 12);
  return r;
}

// PEM fctiw / fctiwz: saturating; result in the low word, high word 0xFFF80000 as Broadway leaves it.
uint64_t fctiw(CPU& c, double b, bool truncate) {
  int32_t v;
  if (std::isnan(b)) {
    v = INT32_MIN;
  } else {
    double r;
    switch (truncate ? 1u : (c.fpscr & 3)) {
      case 0: r = std::nearbyint(b); break;  // host rounding mode mirrors FPSCR[RN] = nearest
      case 1: r = std::trunc(b); break;
      case 2: r = std::ceil(b); break;
      default: r = std::floor(b); break;
    }
    v = r > 2147483647.0 ? INT32_MAX : r < -2147483648.0 ? INT32_MIN : int32_t(r);
  }
  uint64_t out = 0xFFF8000000000000ull | uint32_t(v);
  // A negative input that converts to 0 (incl. -0) sets bit 32 (Dolphin-checked, 182 vectors).
  if (v == 0 && std::signbit(b)) out |= 0x100000000ull;
  return out;
}

// FPSCR[RN] -> MXCSR rounding, FPSCR[NI] (non-IEEE mode) -> flush-to-zero + denormals-are-zero.
void fpscr_changed(CPU& c) {
  // Summary bits are derived, the reserved bit 20 reads 0 (PEM 2.1.4; Dolphin-checked):
  // VX = OR of the VX* bits, FEX = OR of (exception bit AND its enable).
  uint32_t f = c.fpscr & ~0x00000800u;
  bool vx = f & 0x01F80700u;
  f = vx ? (f | 0x20000000u) : (f & ~0x20000000u);
  bool fex = ((f >> 29) & (f >> 7) & 1) ||  // VX & VE
             ((f >> 28) & (f >> 6) & 1) ||  // OX & OE
             ((f >> 27) & (f >> 5) & 1) ||  // UX & UE
             ((f >> 26) & (f >> 4) & 1) ||  // ZX & ZE
             ((f >> 25) & (f >> 3) & 1);    // XX & XE
  c.fpscr = fex ? (f | 0x40000000u) : (f & ~0x40000000u);
  static const unsigned rc[4] = {_MM_ROUND_NEAREST, _MM_ROUND_TOWARD_ZERO, _MM_ROUND_UP, _MM_ROUND_DOWN};
  unsigned csr = _mm_getcsr() & ~(_MM_ROUND_MASK | 0x8040u);
  csr |= rc[c.fpscr & 3];
  if (c.fpscr & 4) csr |= 0x8040u;  // FTZ | DAZ
  _mm_setcsr(csr);
}

// ---- Paired-single quantization (750CL UM 12.4) ---------------------------------------------
namespace {
double dequant(CPU& c, uint32_t ea, uint32_t type, int scale, uint32_t* size) {
  double v;
  switch (type) {
    case 4: *size = 1; v = rd8(c, ea); break;
    case 5: *size = 2; v = rd16(c, ea); break;
    case 6: *size = 1; v = int8_t(rd8(c, ea)); break;
    case 7: *size = 2; v = int16_t(rd16(c, ea)); break;
    default: *size = 4; return lfs_value(rd32(c, ea));  // 0 = float (1-3 reserved: treated as float)
  }
  return round_single(std::ldexp(v, -scale));
}
void quant(CPU& c, uint32_t ea, uint32_t type, int scale, double v, uint32_t* size) {
  if (type < 4) {
    *size = 4;
    uint32_t s = stfs_value(v);
    if ((s & 0x7F800000u) == 0) s &= 0x80000000u;  // denormals flushed to zero (Dolphin-checked)
    wr32(c, ea, s);
    return;
  }
  double s = std::ldexp(v, scale);
  auto clampv = [&](double lo, double hi) { return std::isnan(s) ? 0.0 : s < lo ? lo : s > hi ? hi : s; };
  switch (type) {
    case 4: *size = 1; wr8(c, ea, uint8_t(int32_t(clampv(0, 255)))); break;
    case 5: *size = 2; wr16(c, ea, uint16_t(int32_t(clampv(0, 65535)))); break;
    case 6: *size = 1; wr8(c, ea, uint8_t(int8_t(int32_t(clampv(-128, 127))))); break;
    default: *size = 2; wr16(c, ea, uint16_t(int16_t(int32_t(clampv(-32768, 32767))))); break;
  }
}
int sext6(uint32_t v) { return int(v & 0x3F) - ((v & 0x20) ? 64 : 0); }
}  // namespace

void psq_load(CPU& c, uint32_t frd, uint32_t ea, uint32_t w, uint32_t gqr) {
  uint32_t g = c.gqr[gqr], type = (g >> 16) & 7, size;
  int scale = sext6(g >> 24);
  double v0 = dequant(c, ea, type, scale, &size);
  double v1 = w ? 1.0 : dequant(c, ea + size, type, scale, &size);
  c.f[frd].ps0 = v0;
  c.f[frd].ps1 = v1;
}

void psq_store(CPU& c, uint32_t frs, uint32_t ea, uint32_t w, uint32_t gqr) {
  uint32_t g = c.gqr[gqr], type = g & 7, size;
  int scale = sext6(g >> 8);
  double v0 = c.f[frs].ps0, v1 = c.f[frs].ps1;
  quant(c, ea, type, scale, v0, &size);
  if (!w) quant(c, ea + size, type, scale, v1, &size);
}

// ---- String loads / stores (PEM lswi / lswx / stswi / stswx) ----------------------------------
void lswi(CPU& c, uint32_t rd, uint32_t ea, uint32_t n) {
  uint32_t r = (rd + 31) & 31;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t sh = 24 - 8 * (i & 3);
    if ((i & 3) == 0) {
      r = (r + 1) & 31;
      c.r[r] = 0;
    }
    c.r[r] |= uint32_t(rd8(c, ea + i)) << sh;
  }
}
void stswi(CPU& c, uint32_t rs, uint32_t ea, uint32_t n) {
  uint32_t r = (rs + 31) & 31;
  for (uint32_t i = 0; i < n; ++i) {
    if ((i & 3) == 0) r = (r + 1) & 31;
    wr8(c, ea + i, uint8_t(c.r[r] >> (24 - 8 * (i & 3))));
  }
}

}  // namespace wrc
