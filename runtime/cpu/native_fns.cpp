// Native versions of two small game functions that are hot in big fights (docs/PERFORMANCE.md,
// "The game thread in the memorial fight"). Both are "wrap" entries of hle.txt: true = done here,
// false = the recompiled original runs (nothing was changed). Results are bit for bit the original's;
// `conduit --selftest natives` compares them on random and special inputs. Volatile registers the
// originals leave behind (r0, r3-r7, f0-f13, CR0, CA) are not reproduced: the ABI makes them garbage.
#include <immintrin.h>

#include "core/memory.h"
#include "cpu/guest.h"

namespace wrc::hle {
namespace {
// [ea, ea + n) lies in one mapping of MEM1 or MEM2.
bool in_ram(uint32_t ea, uint32_t n) {
  const uint32_t top = ea & 0xF0000000u, off = ea & 0x0FFFFFFFu;
  const uint32_t size = top == 0x80000000u || top == 0xC0000000u ? kMem1Size
                      : top == 0x90000000u || top == 0xD0000000u ? kMem2Size : 0;
  return off < size && n <= size - off;
}
}  // namespace

// 0x80004388 (r3 destination, r4 byte, r5 size): the loop behind memset.
bool fill_mem(CPU& c) {
  if (!in_ram(c.r[3], c.r[5])) return false;
  std::memset(host(c.r[3]), int(c.r[4] & 0xFF), c.r[5]);
  return true;
}

// 0x80149EF8 (r3 a, r4 b, r5 out): 4 x 4 matrix product in paired singles, out = a * b, each row
// a0 * b[0], then three fused multiply-adds. All inputs are singles, so the 25-bit rounding of the
// multiplier changes nothing and a fused single-precision operation rounds exactly as the original.
// Left to the original: NaN results (PowerPC's NaN rules) and denormal inputs (DAZ would drop them).
bool mtx44_concat(CPU& c) {
  const uint32_t a = c.r[3], b = c.r[4], out = c.r[5];
  if ((c.gqr[0] & 0x00070007u) || !in_ram(a, 64) || !in_ram(b, 64) || !in_ram(out, 64)) return false;
  // The original stores the first rows before it has read everything: same matrix or none, not half.
  const auto halfway = [](uint32_t x, uint32_t y) { return (x & 0x1FFFFFFFu) != (y & 0x1FFFFFFFu) &&
                                                           (x & 0x1FFFFFFFu) - (y & 0x1FFFFFFFu) + 63 < 127; };
  if (halfway(out, a) || halfway(out, b)) return false;
  const __m128i swap = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
  const __m128i expo = _mm_set1_epi32(0x7F800000), mant = _mm_set1_epi32(0x007FFFFF), zero = _mm_setzero_si128();
  const auto denormal = [&](__m128i v) {  // lanes with exponent 0 and a mantissa
    return _mm_andnot_si128(_mm_cmpeq_epi32(_mm_and_si128(v, mant), zero), _mm_cmpeq_epi32(_mm_and_si128(v, expo), zero));
  };
  __m128 ma[4], mb[4], mo[4];
  __m128i bad = zero;
  for (int i = 0; i < 4; ++i) {
    const __m128i va = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(host(a + 16 * i))), swap);
    const __m128i vb = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(host(b + 16 * i))), swap);
    bad = _mm_or_si128(bad, _mm_or_si128(denormal(va), denormal(vb)));
    ma[i] = _mm_castsi128_ps(va);
    mb[i] = _mm_castsi128_ps(vb);
  }
  for (int i = 0; i < 4; ++i) {
    __m128 r = _mm_mul_ps(mb[0], _mm_shuffle_ps(ma[i], ma[i], 0x00));
    r = _mm_fmadd_ps(mb[1], _mm_shuffle_ps(ma[i], ma[i], 0x55), r);
    r = _mm_fmadd_ps(mb[2], _mm_shuffle_ps(ma[i], ma[i], 0xAA), r);
    r = _mm_fmadd_ps(mb[3], _mm_shuffle_ps(ma[i], ma[i], 0xFF), r);
    mo[i] = r;
    bad = _mm_or_si128(bad, _mm_castps_si128(_mm_cmpunord_ps(r, r)));
  }
  if (_mm_movemask_epi8(bad)) return false;
  for (int i = 0; i < 4; ++i) {
    __m128i v = _mm_castps_si128(mo[i]);
    const __m128i sign = _mm_and_si128(v, _mm_set1_epi32(int(0x80000000u)));  // psq_st flushes denormals
    v = _mm_blendv_epi8(v, sign, denormal(v));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(host(out + 16 * i)), _mm_shuffle_epi8(v, swap));
  }
  return true;
}
}  // namespace wrc::hle
