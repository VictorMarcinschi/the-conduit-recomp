#include "ppc.h"

namespace wrc::ppc {

const char* op_name(Op op) {
  static const char* names[] = {
#define WRC_X(n) #n,
      WRC_PPC_OPS(WRC_X)
#undef WRC_X
  };
  return names[size_t(op)];
}

namespace {
// Reserved-field helpers (IBM bit numbering). An instruction whose reserved bits are not zero
// is an invalid form; it decodes as Invalid (it is data, or a word the static pass must report).
inline bool zero(uint32_t w, int from, int to) { return ((w >> (31 - to)) & ((1u << (to - from + 1)) - 1)) == 0; }
inline bool rc0(uint32_t w) { return (w & 1) == 0; }

// BO encodings with their must-be-zero "z" bits (Programming Environments, table 4-20):
// 0000y 0001y 001zy 0100y 0101y 011zy 1z00y 1z01y 1z1zz.
inline bool valid_bo(uint32_t w) {
  const uint32_t bo = (w >> 21) & 31;
  if ((bo & 0x14) == 0) return true;
  if ((bo & 0x14) == 0x04) return (bo & 0x02) == 0;
  if ((bo & 0x14) == 0x10) return (bo & 0x08) == 0;
  return bo == 0x14;
}

Op op31(uint32_t w) {
  const uint32_t xo = (w >> 1) & 0x3FF;
  // XO-form arithmetic: 9-bit XO (bits 22-30), OE at bit 21.
  switch (xo & 0x1FF) {
    case 8: return Op::subfc;
    case 10: return Op::addc;
    case 11: return zero(w, 21, 21) ? Op::mulhwu : Op::Invalid;
    case 40: return Op::subf;
    case 75: return zero(w, 21, 21) ? Op::mulhw : Op::Invalid;
    case 104: return zero(w, 16, 20) ? Op::neg : Op::Invalid;
    case 136: return Op::subfe;
    case 138: return Op::adde;
    case 200: return zero(w, 16, 20) ? Op::subfze : Op::Invalid;
    case 202: return zero(w, 16, 20) ? Op::addze : Op::Invalid;
    case 232: return zero(w, 16, 20) ? Op::subfme : Op::Invalid;
    case 234: return zero(w, 16, 20) ? Op::addme : Op::Invalid;
    case 235: return Op::mullw;
    case 266: return Op::add;
    case 459: return Op::divwu;
    case 491: return Op::divw;
    default: break;
  }
  switch (xo) {
    case 0: return zero(w, 9, 9) && rc0(w) ? Op::cmp : Op::Invalid;
    case 4: return rc0(w) ? Op::tw : Op::Invalid;
    case 19: return zero(w, 11, 20) && rc0(w) ? Op::mfcr : Op::Invalid;
    case 20: return rc0(w) ? Op::lwarx : Op::Invalid;
    case 23: return rc0(w) ? Op::lwzx : Op::Invalid;
    case 24: return Op::slw;
    case 26: return zero(w, 16, 20) ? Op::cntlzw : Op::Invalid;
    case 28: return Op::and_;
    case 32: return zero(w, 9, 9) && rc0(w) ? Op::cmpl : Op::Invalid;
    case 54: return zero(w, 6, 10) && rc0(w) ? Op::dcbst : Op::Invalid;
    case 55: return rc0(w) ? Op::lwzux : Op::Invalid;
    case 60: return Op::andc;
    case 83: return zero(w, 11, 20) && rc0(w) ? Op::mfmsr : Op::Invalid;
    case 86: return zero(w, 6, 8) && rc0(w) ? Op::dcbf : Op::Invalid;
    case 87: return rc0(w) ? Op::lbzx : Op::Invalid;
    case 119: return rc0(w) ? Op::lbzux : Op::Invalid;
    case 124: return Op::nor;
    case 144: return zero(w, 11, 11) && zero(w, 20, 20) && rc0(w) ? Op::mtcrf : Op::Invalid;
    case 146: return zero(w, 11, 14) && zero(w, 16, 20) && rc0(w) ? Op::mtmsr : Op::Invalid;
    case 150: return (w & 1) ? Op::stwcx_ : Op::Invalid;
    case 151: return rc0(w) ? Op::stwx : Op::Invalid;
    case 183: return rc0(w) ? Op::stwux : Op::Invalid;
    case 210: return zero(w, 11, 11) && zero(w, 16, 20) && rc0(w) ? Op::mtsr : Op::Invalid;
    case 215: return rc0(w) ? Op::stbx : Op::Invalid;
    case 242: return zero(w, 11, 15) && rc0(w) ? Op::mtsrin : Op::Invalid;
    case 246: return zero(w, 6, 10) && rc0(w) ? Op::dcbtst : Op::Invalid;
    case 247: return rc0(w) ? Op::stbux : Op::Invalid;
    case 278: return zero(w, 6, 10) && rc0(w) ? Op::dcbt : Op::Invalid;
    case 279: return rc0(w) ? Op::lhzx : Op::Invalid;
    case 284: return Op::eqv;
    case 306: return zero(w, 6, 15) && rc0(w) ? Op::tlbie : Op::Invalid;
    case 310: return rc0(w) ? Op::eciwx : Op::Invalid;
    case 311: return rc0(w) ? Op::lhzux : Op::Invalid;
    case 316: return Op::xor_;
    case 339: return rc0(w) ? Op::mfspr : Op::Invalid;
    case 343: return rc0(w) ? Op::lhax : Op::Invalid;
    case 371: return rc0(w) ? Op::mftb : Op::Invalid;
    case 375: return rc0(w) ? Op::lhaux : Op::Invalid;
    case 407: return rc0(w) ? Op::sthx : Op::Invalid;
    case 412: return Op::orc;
    case 438: return rc0(w) ? Op::ecowx : Op::Invalid;
    case 439: return rc0(w) ? Op::sthux : Op::Invalid;
    case 444: return Op::or_;
    case 467: return rc0(w) ? Op::mtspr : Op::Invalid;
    case 470: return zero(w, 6, 10) && rc0(w) ? Op::dcbi : Op::Invalid;
    case 476: return Op::nand;
    case 512: return zero(w, 9, 20) && rc0(w) ? Op::mcrxr : Op::Invalid;
    case 533: return rc0(w) ? Op::lswx : Op::Invalid;
    case 534: return rc0(w) ? Op::lwbrx : Op::Invalid;
    case 535: return rc0(w) ? Op::lfsx : Op::Invalid;
    case 536: return Op::srw;
    case 566: return zero(w, 6, 20) && rc0(w) ? Op::tlbsync : Op::Invalid;
    case 567: return rc0(w) ? Op::lfsux : Op::Invalid;
    case 595: return zero(w, 11, 11) && zero(w, 16, 20) && rc0(w) ? Op::mfsr : Op::Invalid;
    case 597: return rc0(w) ? Op::lswi : Op::Invalid;
    case 598: return zero(w, 6, 8) && zero(w, 11, 20) && rc0(w) ? Op::sync : Op::Invalid;
    case 599: return rc0(w) ? Op::lfdx : Op::Invalid;
    case 631: return rc0(w) ? Op::lfdux : Op::Invalid;
    case 659: return zero(w, 11, 15) && rc0(w) ? Op::mfsrin : Op::Invalid;
    case 661: return rc0(w) ? Op::stswx : Op::Invalid;
    case 662: return rc0(w) ? Op::stwbrx : Op::Invalid;
    case 663: return rc0(w) ? Op::stfsx : Op::Invalid;
    case 695: return rc0(w) ? Op::stfsux : Op::Invalid;
    case 725: return rc0(w) ? Op::stswi : Op::Invalid;
    case 727: return rc0(w) ? Op::stfdx : Op::Invalid;
    case 759: return rc0(w) ? Op::stfdux : Op::Invalid;
    case 790: return rc0(w) ? Op::lhbrx : Op::Invalid;
    case 792: return Op::sraw;
    case 824: return Op::srawi;
    case 854: return zero(w, 6, 20) && rc0(w) ? Op::eieio : Op::Invalid;
    case 918: return rc0(w) ? Op::sthbrx : Op::Invalid;
    case 922: return zero(w, 16, 20) ? Op::extsh : Op::Invalid;
    case 954: return zero(w, 16, 20) ? Op::extsb : Op::Invalid;
    case 982: return zero(w, 6, 10) && rc0(w) ? Op::icbi : Op::Invalid;
    case 983: return rc0(w) ? Op::stfiwx : Op::Invalid;
    case 1014: return zero(w, 6, 10) && rc0(w) ? Op::dcbz : Op::Invalid;
    default: return Op::Invalid;
  }
}

Op op19(uint32_t w) {
  switch ((w >> 1) & 0x3FF) {
    case 0: return zero(w, 9, 10) && zero(w, 14, 20) && rc0(w) ? Op::mcrf : Op::Invalid;
    case 16: return zero(w, 16, 18) && valid_bo(w) ? Op::bclr : Op::Invalid;
    case 33: return rc0(w) ? Op::crnor : Op::Invalid;
    case 50: return zero(w, 6, 20) && rc0(w) ? Op::rfi : Op::Invalid;
    case 129: return rc0(w) ? Op::crandc : Op::Invalid;
    case 150: return zero(w, 6, 20) && rc0(w) ? Op::isync : Op::Invalid;
    case 193: return rc0(w) ? Op::crxor : Op::Invalid;
    case 225: return rc0(w) ? Op::crnand : Op::Invalid;
    case 257: return rc0(w) ? Op::crand : Op::Invalid;
    case 289: return rc0(w) ? Op::creqv : Op::Invalid;
    case 417: return rc0(w) ? Op::crorc : Op::Invalid;
    case 449: return rc0(w) ? Op::cror : Op::Invalid;
    case 528: return zero(w, 16, 18) && valid_bo(w) ? Op::bcctr : Op::Invalid;
    default: return Op::Invalid;
  }
}

Op op59(uint32_t w) {
  switch ((w >> 1) & 0x1F) {
    case 18: return zero(w, 21, 25) ? Op::fdivs : Op::Invalid;
    case 20: return zero(w, 21, 25) ? Op::fsubs : Op::Invalid;
    case 21: return zero(w, 21, 25) ? Op::fadds : Op::Invalid;
    case 24: return zero(w, 11, 15) && zero(w, 21, 25) ? Op::fres : Op::Invalid;
    case 25: return zero(w, 16, 20) ? Op::fmuls : Op::Invalid;
    case 28: return Op::fmsubs;
    case 29: return Op::fmadds;
    case 30: return Op::fnmsubs;
    case 31: return Op::fnmadds;
    default: return Op::Invalid;
  }
}

Op op63(uint32_t w) {
  switch ((w >> 1) & 0x1F) {
    case 18: return zero(w, 21, 25) ? Op::fdiv : Op::Invalid;
    case 20: return zero(w, 21, 25) ? Op::fsub : Op::Invalid;
    case 21: return zero(w, 21, 25) ? Op::fadd : Op::Invalid;
    case 23: return Op::fsel;
    case 25: return zero(w, 16, 20) ? Op::fmul : Op::Invalid;
    case 26: return zero(w, 11, 15) && zero(w, 21, 25) ? Op::frsqrte : Op::Invalid;
    case 28: return Op::fmsub;
    case 29: return Op::fmadd;
    case 30: return Op::fnmsub;
    case 31: return Op::fnmadd;
    default: break;
  }
  switch ((w >> 1) & 0x3FF) {
    case 0: return zero(w, 9, 10) && rc0(w) ? Op::fcmpu : Op::Invalid;
    case 12: return zero(w, 11, 15) ? Op::frsp : Op::Invalid;
    case 14: return zero(w, 11, 15) ? Op::fctiw : Op::Invalid;
    case 15: return zero(w, 11, 15) ? Op::fctiwz : Op::Invalid;
    case 32: return zero(w, 9, 10) && rc0(w) ? Op::fcmpo : Op::Invalid;
    case 38: return zero(w, 11, 20) ? Op::mtfsb1 : Op::Invalid;
    case 40: return zero(w, 11, 15) ? Op::fneg : Op::Invalid;
    case 64: return zero(w, 9, 10) && zero(w, 14, 20) && rc0(w) ? Op::mcrfs : Op::Invalid;
    case 70: return zero(w, 11, 20) ? Op::mtfsb0 : Op::Invalid;
    case 72: return zero(w, 11, 15) ? Op::fmr : Op::Invalid;
    case 134: return zero(w, 9, 15) && zero(w, 20, 20) ? Op::mtfsfi : Op::Invalid;
    case 136: return zero(w, 11, 15) ? Op::fnabs : Op::Invalid;
    case 264: return zero(w, 11, 15) ? Op::fabs : Op::Invalid;
    case 583: return zero(w, 11, 20) ? Op::mffs : Op::Invalid;
    case 711: return zero(w, 6, 6) && zero(w, 15, 15) ? Op::mtfsf : Op::Invalid;
    default: return Op::Invalid;
  }
}

Op op4(uint32_t w) {
  // Indexed quantized loads/stores: 6-bit XO in bits 25-30 (W at 21, I at 22-24).
  switch ((w >> 1) & 0x3F) {
    case 6: return rc0(w) ? Op::psq_lx : Op::Invalid;
    case 7: return rc0(w) ? Op::psq_stx : Op::Invalid;
    case 38: return rc0(w) ? Op::psq_lux : Op::Invalid;
    case 39: return rc0(w) ? Op::psq_stux : Op::Invalid;
    default: break;
  }
  switch ((w >> 1) & 0x1F) {
    case 10: return Op::ps_sum0;
    case 11: return Op::ps_sum1;
    case 12: return zero(w, 16, 20) ? Op::ps_muls0 : Op::Invalid;
    case 13: return zero(w, 16, 20) ? Op::ps_muls1 : Op::Invalid;
    case 14: return Op::ps_madds0;
    case 15: return Op::ps_madds1;
    case 18: return zero(w, 21, 25) ? Op::ps_div : Op::Invalid;
    case 20: return zero(w, 21, 25) ? Op::ps_sub : Op::Invalid;
    case 21: return zero(w, 21, 25) ? Op::ps_add : Op::Invalid;
    case 23: return Op::ps_sel;
    case 24: return zero(w, 11, 15) && zero(w, 21, 25) ? Op::ps_res : Op::Invalid;
    case 25: return zero(w, 16, 20) ? Op::ps_mul : Op::Invalid;
    case 26: return zero(w, 11, 15) && zero(w, 21, 25) ? Op::ps_rsqrte : Op::Invalid;
    case 28: return Op::ps_msub;
    case 29: return Op::ps_madd;
    case 30: return Op::ps_nmsub;
    case 31: return Op::ps_nmadd;
    default: break;
  }
  switch ((w >> 1) & 0x3FF) {
    case 0: return zero(w, 9, 10) && rc0(w) ? Op::ps_cmpu0 : Op::Invalid;
    case 32: return zero(w, 9, 10) && rc0(w) ? Op::ps_cmpo0 : Op::Invalid;
    case 40: return zero(w, 11, 15) ? Op::ps_neg : Op::Invalid;
    case 64: return zero(w, 9, 10) && rc0(w) ? Op::ps_cmpu1 : Op::Invalid;
    case 72: return zero(w, 11, 15) ? Op::ps_mr : Op::Invalid;
    case 96: return zero(w, 9, 10) && rc0(w) ? Op::ps_cmpo1 : Op::Invalid;
    case 136: return zero(w, 11, 15) ? Op::ps_nabs : Op::Invalid;
    case 264: return zero(w, 11, 15) ? Op::ps_abs : Op::Invalid;
    case 528: return Op::ps_merge00;
    case 560: return Op::ps_merge01;
    case 592: return Op::ps_merge10;
    case 624: return Op::ps_merge11;
    case 1014: return zero(w, 6, 10) && rc0(w) ? Op::dcbz_l : Op::Invalid;
    default: return Op::Invalid;
  }
}
}  // namespace

Insn decode(uint32_t w) {
  Insn in;
  in.w = w;
  switch (w >> 26) {
    case 3: in.op = Op::twi; break;
    case 4: in.op = op4(w); break;
    case 7: in.op = Op::mulli; break;
    case 8: in.op = Op::subfic; break;
    case 10: in.op = zero(w, 9, 9) ? Op::cmpli : Op::Invalid; break;
    case 11: in.op = zero(w, 9, 9) ? Op::cmpi : Op::Invalid; break;
    case 12: in.op = Op::addic; break;
    case 13: in.op = Op::addic_; break;
    case 14: in.op = Op::addi; break;
    case 15: in.op = Op::addis; break;
    case 16: in.op = valid_bo(w) ? Op::bc : Op::Invalid; break;
    case 17: in.op = zero(w, 6, 19) && zero(w, 27, 29) && ((w >> 1) & 1) && rc0(w) ? Op::sc : Op::Invalid; break;
    case 18: in.op = Op::b; break;
    case 19: in.op = op19(w); break;
    case 20: in.op = Op::rlwimi; break;
    case 21: in.op = Op::rlwinm; break;
    case 23: in.op = Op::rlwnm; break;
    case 24: in.op = Op::ori; break;
    case 25: in.op = Op::oris; break;
    case 26: in.op = Op::xori; break;
    case 27: in.op = Op::xoris; break;
    case 28: in.op = Op::andi_; break;
    case 29: in.op = Op::andis_; break;
    case 31: in.op = op31(w); break;
    case 32: in.op = Op::lwz; break;
    case 33: in.op = Op::lwzu; break;
    case 34: in.op = Op::lbz; break;
    case 35: in.op = Op::lbzu; break;
    case 36: in.op = Op::stw; break;
    case 37: in.op = Op::stwu; break;
    case 38: in.op = Op::stb; break;
    case 39: in.op = Op::stbu; break;
    case 40: in.op = Op::lhz; break;
    case 41: in.op = Op::lhzu; break;
    case 42: in.op = Op::lha; break;
    case 43: in.op = Op::lhau; break;
    case 44: in.op = Op::sth; break;
    case 45: in.op = Op::sthu; break;
    case 46: in.op = Op::lmw; break;
    case 47: in.op = Op::stmw; break;
    case 48: in.op = Op::lfs; break;
    case 49: in.op = Op::lfsu; break;
    case 50: in.op = Op::lfd; break;
    case 51: in.op = Op::lfdu; break;
    case 52: in.op = Op::stfs; break;
    case 53: in.op = Op::stfsu; break;
    case 54: in.op = Op::stfd; break;
    case 55: in.op = Op::stfdu; break;
    case 56: in.op = Op::psq_l; break;
    case 57: in.op = Op::psq_lu; break;
    case 59: in.op = op59(w); break;
    case 60: in.op = Op::psq_st; break;
    case 61: in.op = Op::psq_stu; break;
    case 63: in.op = op63(w); break;
    default: in.op = Op::Invalid; break;
  }
  return in;
}

}  // namespace wrc::ppc
