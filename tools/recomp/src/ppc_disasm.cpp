// objdump "-M broadway,raw" compatible text, used to check the decoder against GNU binutils.
#include <cstdarg>
#include <cstdio>
#include <string>

#include "ppc.h"

namespace wrc::ppc {
namespace {
std::string fmt(const char* f, ...) {
  char buf[128];
  va_list ap;
  va_start(ap, f);
  vsnprintf(buf, sizeof buf, f, ap);
  va_end(ap);
  return buf;
}
std::string r(uint32_t n) { return fmt("r%u", n); }
std::string fr(uint32_t n) { return fmt("f%u", n); }
std::string ra0(uint32_t n) { return n ? r(n) : std::string("0"); }
std::string crf(uint32_t n) { return fmt("cr%u", n); }
std::string crb(uint32_t n) {
  static const char* names[] = {"lt", "gt", "eq", "so"};
  if (n < 4) return names[n];
  return fmt("4*cr%u+%s", n / 4, names[n % 4]);
}
std::string hex(uint32_t v) { return fmt("0x%x", v); }

std::string mnem(const Insn& in) {
  std::string m = op_name(in.op);
  if (!m.empty() && m.back() == '_') {
    m.pop_back();
    // Ops whose name ends in '_' because the mnemonic itself carries the dot.
    switch (in.op) {
      case Op::addic_: case Op::andi_: case Op::andis_: case Op::stwcx_: m += '.'; break;
      default: break;
    }
  }
  return m;
}

bool has_oe(Op op) {
  switch (op) {
    case Op::subfc: case Op::addc: case Op::subf: case Op::neg: case Op::subfe: case Op::adde:
    case Op::subfze: case Op::addze: case Op::subfme: case Op::addme: case Op::mullw: case Op::add:
    case Op::divwu: case Op::divw: return true;
    default: return false;
  }
}

bool has_rc(Op op) {
  switch (op) {
    case Op::subfc: case Op::addc: case Op::mulhwu: case Op::slw: case Op::cntlzw: case Op::and_:
    case Op::subf: case Op::andc: case Op::mulhw: case Op::neg: case Op::nor: case Op::subfe:
    case Op::adde: case Op::subfze: case Op::addze: case Op::subfme: case Op::addme: case Op::mullw:
    case Op::add: case Op::eqv: case Op::xor_: case Op::orc: case Op::or_: case Op::divwu:
    case Op::nand: case Op::divw: case Op::srw: case Op::sraw: case Op::srawi: case Op::extsh:
    case Op::extsb: case Op::rlwimi: case Op::rlwinm: case Op::rlwnm:
    case Op::fdivs: case Op::fsubs: case Op::fadds: case Op::fres: case Op::fmuls: case Op::fmsubs:
    case Op::fmadds: case Op::fnmsubs: case Op::fnmadds: case Op::frsp: case Op::fctiw:
    case Op::fctiwz: case Op::mtfsb1: case Op::fneg: case Op::mtfsb0: case Op::fmr: case Op::mtfsfi:
    case Op::fnabs: case Op::fabs: case Op::mffs: case Op::mtfsf: case Op::fdiv: case Op::fsub:
    case Op::fadd: case Op::fsel: case Op::fmul: case Op::frsqrte: case Op::fmsub: case Op::fmadd:
    case Op::fnmsub: case Op::fnmadd:
    case Op::ps_neg: case Op::ps_mr: case Op::ps_nabs: case Op::ps_abs: case Op::ps_merge00:
    case Op::ps_merge01: case Op::ps_merge10: case Op::ps_merge11: case Op::ps_sum0: case Op::ps_sum1:
    case Op::ps_muls0: case Op::ps_muls1: case Op::ps_madds0: case Op::ps_madds1: case Op::ps_div:
    case Op::ps_sub: case Op::ps_add: case Op::ps_sel: case Op::ps_res: case Op::ps_mul:
    case Op::ps_rsqrte: case Op::ps_msub: case Op::ps_madd: case Op::ps_nmsub: case Op::ps_nmadd:
      return true;
    default: return false;
  }
}
}  // namespace

std::string disasm(const Insn& in, uint32_t pc) {
  if (in.op == Op::Invalid) return fmt(".long 0x%x", in.w);
  std::string m = mnem(in);
  if (in.op == Op::bc || in.op == Op::b) {
    if (in.lk()) m += 'l';
    if (in.aa()) m += 'a';
  } else if (in.op == Op::bclr || in.op == Op::bcctr) {
    if (in.lk()) m += 'l';
  } else {
    if (has_oe(in.op) && in.oe()) m += 'o';
    if (has_rc(in.op) && in.rc()) m += '.';
  }
  const uint32_t D = in.rD(), A = in.rA(), B = in.rB(), C = in.rC();
  std::string o;
  switch (in.op) {
    case Op::twi: o = fmt("%u,", D) + r(A) + fmt(",%d", in.simm()); break;
    case Op::tw: o = fmt("%u,", D) + r(A) + "," + r(B); break;
    case Op::mulli: case Op::subfic: case Op::addic: case Op::addic_:
      o = r(D) + "," + r(A) + fmt(",%d", in.simm()); break;
    case Op::addi: case Op::addis: o = r(D) + "," + ra0(A) + fmt(",%d", in.simm()); break;
    case Op::cmpi: o = crf(in.crfD()) + fmt(",%u,", in.bits(10, 10)) + r(A) + fmt(",%d", in.simm()); break;
    case Op::cmpli: o = crf(in.crfD()) + fmt(",%u,", in.bits(10, 10)) + r(A) + fmt(",%u", in.uimm()); break;
    case Op::cmp: case Op::cmpl: o = crf(in.crfD()) + fmt(",%u,", in.bits(10, 10)) + r(A) + "," + r(B); break;
    case Op::bc: o = fmt("%u,", D) + crb(A) + "," + hex(in.aa() ? uint32_t(in.bd()) : pc + in.bd()); break;
    case Op::b: o = hex(in.aa() ? uint32_t(in.li()) : pc + in.li()); break;
    case Op::sc: o = fmt("%u", in.bits(20, 26)); break;
    case Op::mcrf: case Op::mcrfs: o = crf(in.crfD()) + "," + crf(in.crfS()); break;
    case Op::bclr: case Op::bcctr: o = fmt("%u,", D) + crb(A) + fmt(",%u", in.bits(19, 20)); break;
    case Op::crnor: case Op::crandc: case Op::crxor: case Op::crnand: case Op::crand: case Op::creqv:
    case Op::crorc: case Op::cror: o = crb(D) + "," + crb(A) + "," + crb(B); break;
    case Op::rfi: case Op::isync: case Op::tlbsync: case Op::eieio: break;
    case Op::rlwimi: case Op::rlwinm: o = r(A) + "," + r(D) + fmt(",%u,%u,%u", B, C, in.me()); break;
    case Op::rlwnm: o = r(A) + "," + r(D) + "," + r(B) + fmt(",%u,%u", C, in.me()); break;
    case Op::ori: case Op::oris: case Op::xori: case Op::xoris: case Op::andi_: case Op::andis_:
      o = r(A) + "," + r(D) + fmt(",%u", in.uimm()); break;
    case Op::subfc: case Op::addc: case Op::mulhwu: case Op::subf: case Op::mulhw: case Op::subfe:
    case Op::adde: case Op::mullw: case Op::add: case Op::divwu: case Op::divw:
      o = r(D) + "," + r(A) + "," + r(B); break;
    case Op::neg: case Op::subfze: case Op::addze: case Op::subfme: case Op::addme: o = r(D) + "," + r(A); break;
    case Op::slw: case Op::and_: case Op::andc: case Op::nor: case Op::eqv: case Op::xor_: case Op::orc:
    case Op::or_: case Op::nand: case Op::srw: case Op::sraw:
      o = r(A) + "," + r(D) + "," + r(B); break;
    case Op::srawi: o = r(A) + "," + r(D) + fmt(",%u", B); break;
    case Op::cntlzw: case Op::extsh: case Op::extsb: o = r(A) + "," + r(D); break;
    case Op::mfcr: o = r(D) + ",-1"; break;  // objdump prints the absent FXM as -1
    case Op::mfmsr: o = r(D); break;
    case Op::mtmsr: o = r(D) + fmt(",%u", in.bits(15, 15)); break;
    case Op::mtcrf: o = fmt("%u,", in.bits(12, 19)) + r(D); break;
    case Op::lwarx: case Op::lwzx: case Op::lwzux: case Op::lbzx: case Op::lbzux: case Op::stwcx_:
    case Op::stwx: case Op::stwux: case Op::stbx: case Op::stbux: case Op::lhzx: case Op::lhzux:
    case Op::lhax: case Op::lhaux: case Op::sthx: case Op::sthux: case Op::lswx: case Op::lwbrx:
    case Op::stswx: case Op::stwbrx: case Op::lhbrx: case Op::sthbrx: case Op::eciwx: case Op::ecowx:
      o = r(D) + "," + ra0(A) + "," + r(B); break;
    case Op::lfsx: case Op::lfsux: case Op::lfdx: case Op::lfdux: case Op::stfsx: case Op::stfsux:
    case Op::stfdx: case Op::stfdux: case Op::stfiwx:
      o = fr(D) + "," + ra0(A) + "," + r(B); break;
    case Op::dcbst: case Op::dcbi: case Op::dcbt: case Op::dcbtst: case Op::dcbz: case Op::icbi:
    case Op::dcbz_l:
      o = ra0(A) + "," + r(B); break;
    case Op::dcbf: o = ra0(A) + "," + r(B) + fmt(",%u", in.bits(9, 10)); break;
    case Op::mtsr: o = fmt("%u,", in.bits(12, 15)) + r(D); break;
    case Op::mfsr: o = r(D) + fmt(",%u", in.bits(12, 15)); break;
    case Op::mtsrin: o = r(D) + "," + r(B); break;
    case Op::mfsrin: o = r(D) + "," + r(B); break;
    case Op::tlbie: o = r(B); break;
    case Op::sync: o = fmt("%u", in.bits(9, 10)); break;
    case Op::mfspr: o = r(D) + fmt(",%u", in.spr()); break;
    case Op::mftb: o = r(D) + fmt(",%u", in.spr()); break;
    case Op::mtspr: o = fmt("%u,", in.spr()) + r(D); break;
    case Op::mcrxr: o = crf(in.crfD()); break;
    case Op::lswi: case Op::stswi: o = r(D) + "," + ra0(A) + fmt(",%u", B); break;
    case Op::lwz: case Op::lwzu: case Op::lbz: case Op::lbzu: case Op::stw: case Op::stwu: case Op::stb:
    case Op::stbu: case Op::lhz: case Op::lhzu: case Op::lha: case Op::lhau: case Op::sth: case Op::sthu:
    case Op::lmw: case Op::stmw:
      o = r(D) + fmt(",%d(", in.simm()) + ra0(A) + ")"; break;
    case Op::lfs: case Op::lfsu: case Op::lfd: case Op::lfdu: case Op::stfs: case Op::stfsu: case Op::stfd:
    case Op::stfdu:
      o = fr(D) + fmt(",%d(", in.simm()) + ra0(A) + ")"; break;
    case Op::psq_l: case Op::psq_lu: case Op::psq_st: case Op::psq_stu:
      o = fr(D) + fmt(",%d(", in.ps_d()) + ra0(A) + fmt("),%u,%u", in.ps_w(), in.ps_i()); break;
    case Op::psq_lx: case Op::psq_stx: case Op::psq_lux: case Op::psq_stux:
      o = fr(D) + "," + r(A) + "," + r(B) + fmt(",%u,%u", in.psx_w(), in.psx_i()); break;
    case Op::fdivs: case Op::fsubs: case Op::fadds: case Op::fdiv: case Op::fsub: case Op::fadd:
    case Op::ps_div: case Op::ps_sub: case Op::ps_add: case Op::ps_merge00: case Op::ps_merge01:
    case Op::ps_merge10: case Op::ps_merge11:
      o = fr(D) + "," + fr(A) + "," + fr(B); break;
    case Op::fmuls: case Op::fmul: case Op::ps_mul: case Op::ps_muls0: case Op::ps_muls1:
      o = fr(D) + "," + fr(A) + "," + fr(C); break;
    case Op::fmsubs: case Op::fmadds: case Op::fnmsubs: case Op::fnmadds: case Op::fsel: case Op::fmsub:
    case Op::fmadd: case Op::fnmsub: case Op::fnmadd: case Op::ps_sum0: case Op::ps_sum1:
    case Op::ps_madds0: case Op::ps_madds1: case Op::ps_sel: case Op::ps_msub: case Op::ps_madd:
    case Op::ps_nmsub: case Op::ps_nmadd:
      o = fr(D) + "," + fr(A) + "," + fr(C) + "," + fr(B); break;
    case Op::fres: case Op::frsqrte: o = fr(D) + "," + fr(B) + fmt(",%u", A); break;
    case Op::ps_res: case Op::ps_rsqrte: case Op::frsp: case Op::fctiw: case Op::fctiwz: case Op::fneg:
    case Op::fmr: case Op::fnabs: case Op::fabs: case Op::ps_neg: case Op::ps_mr: case Op::ps_nabs:
    case Op::ps_abs:
      o = fr(D) + "," + fr(B); break;
    case Op::fcmpu: case Op::fcmpo: case Op::ps_cmpu0: case Op::ps_cmpo0: case Op::ps_cmpu1:
    case Op::ps_cmpo1:
      o = crf(in.crfD()) + "," + fr(A) + "," + fr(B); break;
    case Op::mtfsb0: case Op::mtfsb1: o = fmt("%u", D); break;
    case Op::mtfsfi: o = crf(in.crfD()) + fmt(",%u", in.bits(16, 19)); break;
    case Op::mffs: o = fr(D); break;
    case Op::mtfsf: o = fmt("%u,", in.bits(7, 14)) + fr(B); break;
    default: o = "?"; break;
  }
  if (o.empty()) return m;
  char pad[16];
  snprintf(pad, sizeof pad, "%-7s ", m.c_str());
  return pad + o;
}

}  // namespace wrc::ppc
