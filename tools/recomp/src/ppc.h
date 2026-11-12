// Broadway (PowerPC 750CL: 32-bit UISA/VEA/OEA as implemented on the 750 + paired singles).
// Decoder: instruction word -> Op. Field accessors read the raw word. The disassembler prints
// GNU objdump's "-M broadway,raw" syntax so the decoder can be checked word for word against it.
// Sources: IBM PowerPC 750CL User's Manual (paired-single encodings, ch. 12),
// PowerPC Microprocessor Family: The Programming Environments (32-bit) (all other encodings).
#pragma once
#include <cstdint>
#include <string>

namespace wrc::ppc {

#define WRC_PPC_OPS(X)                                                                          \
  X(Invalid) X(twi) X(mulli) X(subfic) X(cmpli) X(cmpi) X(addic) X(addic_) X(addi) X(addis)     \
  X(bc) X(sc) X(b)                                                                              \
  X(mcrf) X(bclr) X(crnor) X(rfi) X(crandc) X(isync) X(crxor) X(crnand) X(crand) X(creqv)       \
  X(crorc) X(cror) X(bcctr)                                                                     \
  X(rlwimi) X(rlwinm) X(rlwnm) X(ori) X(oris) X(xori) X(xoris) X(andi_) X(andis_)               \
  X(cmp) X(tw) X(subfc) X(addc) X(mulhwu) X(mfcr) X(lwarx) X(lwzx) X(slw) X(cntlzw) X(and_)     \
  X(cmpl) X(subf) X(dcbst) X(lwzux) X(andc) X(mulhw) X(mfmsr) X(dcbf) X(lbzx) X(neg) X(lbzux)   \
  X(nor) X(subfe) X(adde) X(mtcrf) X(mtmsr) X(stwcx_) X(stwx) X(stwux) X(subfze) X(addze)       \
  X(mtsr) X(stbx) X(subfme) X(addme) X(mullw) X(mtsrin) X(dcbtst) X(stbux) X(add) X(dcbt)       \
  X(lhzx) X(eqv) X(tlbie) X(eciwx) X(lhzux) X(xor_) X(mfspr) X(lhax) X(mftb) X(lhaux) X(sthx)   \
  X(orc) X(ecowx) X(sthux) X(or_) X(divwu) X(mtspr) X(dcbi) X(nand) X(divw) X(mcrxr) X(lswx)    \
  X(lwbrx) X(lfsx) X(srw) X(tlbsync) X(lfsux) X(mfsr) X(lswi) X(sync) X(lfdx) X(lfdux)         \
  X(mfsrin) X(stswx) X(stwbrx) X(stfsx) X(stfsux) X(stswi) X(stfdx) X(stfdux) X(lhbrx) X(sraw)  \
  X(srawi) X(eieio) X(sthbrx) X(extsh) X(extsb) X(icbi) X(stfiwx) X(dcbz)                       \
  X(lwz) X(lwzu) X(lbz) X(lbzu) X(stw) X(stwu) X(stb) X(stbu) X(lhz) X(lhzu) X(lha) X(lhau)     \
  X(sth) X(sthu) X(lmw) X(stmw) X(lfs) X(lfsu) X(lfd) X(lfdu) X(stfs) X(stfsu) X(stfd) X(stfdu) \
  X(psq_l) X(psq_lu) X(psq_st) X(psq_stu)                                                       \
  X(fdivs) X(fsubs) X(fadds) X(fres) X(fmuls) X(fmsubs) X(fmadds) X(fnmsubs) X(fnmadds)         \
  X(fcmpu) X(frsp) X(fctiw) X(fctiwz) X(fcmpo) X(mtfsb1) X(fneg) X(mcrfs) X(mtfsb0) X(fmr)      \
  X(mtfsfi) X(fnabs) X(fabs) X(mffs) X(mtfsf)                                                   \
  X(fdiv) X(fsub) X(fadd) X(fsel) X(fmul) X(frsqrte) X(fmsub) X(fmadd) X(fnmsub) X(fnmadd)      \
  X(ps_cmpu0) X(ps_cmpo0) X(ps_neg) X(ps_cmpu1) X(ps_mr) X(ps_cmpo1) X(ps_nabs) X(ps_abs)       \
  X(ps_merge00) X(ps_merge01) X(ps_merge10) X(ps_merge11) X(dcbz_l)                             \
  X(psq_lx) X(psq_stx) X(psq_lux) X(psq_stux)                                                   \
  X(ps_sum0) X(ps_sum1) X(ps_muls0) X(ps_muls1) X(ps_madds0) X(ps_madds1) X(ps_div) X(ps_sub)   \
  X(ps_add) X(ps_sel) X(ps_res) X(ps_mul) X(ps_rsqrte) X(ps_msub) X(ps_madd) X(ps_nmsub)        \
  X(ps_nmadd)

enum class Op : uint16_t {
#define WRC_X(n) n,
  WRC_PPC_OPS(WRC_X)
#undef WRC_X
  Count
};

const char* op_name(Op op);  // base mnemonic, e.g. "and" for Op::and_, "addic." for addic_

struct Insn {
  uint32_t w = 0;
  Op op = Op::Invalid;

  // Field accessors (IBM bit numbering: bit 0 = MSB).
  uint32_t bits(int from, int to) const { return (w >> (31 - to)) & ((1u << (to - from + 1)) - 1); }
  uint32_t opcd() const { return w >> 26; }
  uint32_t rD() const { return bits(6, 10); }  // also rS, frD, frS, BO, TO, crbD
  uint32_t rA() const { return bits(11, 15); }  // also frA, BI, crbA
  uint32_t rB() const { return bits(16, 20); }  // also frB, crbB, SH (rlw*)
  uint32_t rC() const { return bits(21, 25); }  // frC, MB (rlw*)
  uint32_t me() const { return bits(26, 30); }
  uint32_t crfD() const { return bits(6, 8); }
  uint32_t crfS() const { return bits(11, 13); }
  bool rc() const { return w & 1; }
  bool oe() const { return (w >> 10) & 1; }
  bool lk() const { return w & 1; }
  bool aa() const { return (w >> 1) & 1; }
  int32_t simm() const { return int16_t(w & 0xFFFF); }
  uint32_t uimm() const { return w & 0xFFFF; }
  uint32_t spr() const { return (bits(16, 20) << 5) | bits(11, 15); }
  int32_t bd() const { return int16_t(w & 0xFFFC); }
  int32_t li() const { return int32_t((w & 0x03FFFFFC) << 6) >> 6; }
  // Paired-single quantized loads/stores.
  int32_t ps_d() const { return int32_t((w & 0xFFF) << 20) >> 20; }  // 12-bit displacement
  uint32_t ps_w() const { return bits(16, 16); }
  uint32_t ps_i() const { return bits(17, 19); }
  uint32_t psx_w() const { return bits(21, 21); }
  uint32_t psx_i() const { return bits(22, 24); }
};

Insn decode(uint32_t word);

// GNU objdump "-M broadway,raw" text ("mnemonic operands", single space after the mnemonic
// padded to 7 columns like objdump; callers compare whitespace-normalised).
std::string disasm(const Insn& in, uint32_t pc);

}  // namespace wrc::ppc
