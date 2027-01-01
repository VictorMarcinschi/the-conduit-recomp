// Code generator: one C++ function per guest function. See docs/RECOMPILER.md.
#include "codegen.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <vector>

namespace wrc {
using ppc::Insn;
using ppc::Op;

bool CodegenConfig::load_hle(const std::string& path, std::string* err) {
  std::ifstream in(path);
  if (!in) {
    *err = "cannot open " + path;
    return false;
  }
  std::string line;
  while (std::getline(in, line)) {
    auto h = line.find('#');
    if (h != std::string::npos) line.resize(h);
    std::istringstream ss(line);
    std::string a, name, kind;
    if (!(ss >> a >> name)) continue;
    const uint32_t addr = uint32_t(std::strtoul(a.c_str(), nullptr, 0));
    hle[addr] = name;
    if (ss >> kind && kind == "wrap") wrap.insert(addr);
  }
  return true;
}

bool CodegenConfig::load_symbols(const std::string& path, std::string* err) {
  std::ifstream in(path);
  if (!in) {
    *err = "cannot open " + path;
    return false;
  }
  std::string line;
  while (std::getline(in, line)) {
    auto h = line.find('#');
    if (h != std::string::npos) line.resize(h);
    std::istringstream ss(line);
    std::string name, a;
    if (!(ss >> name >> a)) continue;
    symbols[name] = uint32_t(std::strtoul(a.c_str(), nullptr, 0));
  }
  return true;
}

namespace {
std::string fmt(const char* f, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, f);
  vsnprintf(buf, sizeof buf, f, ap);
  va_end(ap);
  return buf;
}
std::string fn_name(uint32_t a) { return fmt("f_%08X", a); }
// Leaves an unchanged file untouched, so a config change does not rebuild 58 MB of generated code.
void write_if_changed(const std::string& path, const std::string& text) {
  std::ifstream in(path, std::ios::binary);
  if (in) {
    std::string old((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (old == text) return;
  }
  std::ofstream(path, std::ios::binary) << text;
}
// MASK(mb, me) with wrap-around when mb > me (PEM 4.2.1.4).
uint32_t mask(uint32_t mb, uint32_t me) {
  uint32_t a = 0xFFFFFFFFu >> mb, b = me == 31 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (me + 1));
  return mb <= me ? (a & b) : (a | b);
}
std::string R(uint32_t n) { return fmt("c.r[%u]", n); }
std::string F0(uint32_t n) { return fmt("c.f[%u].ps0", n); }
std::string F1(uint32_t n) { return fmt("c.f[%u].ps1", n); }
// rA|0 + d
std::string ea_d(const Insn& in) {
  if (in.rA() == 0) return fmt("0x%08Xu", uint32_t(in.simm()));
  return fmt("(c.r[%u] + 0x%08Xu)", in.rA(), uint32_t(in.simm()));
}
std::string ea_x(const Insn& in) {
  if (in.rA() == 0) return R(in.rB());
  return fmt("(c.r[%u] + c.r[%u])", in.rA(), in.rB());
}

class FuncEmitter {
 public:
  FuncEmitter(const Analysis& an, const Function& f, std::string& out, CodegenStats& st, bool poll,
              std::string name = {})
      : an_(an), f_(f), o_(out), st_(st), poll_(poll), name_(std::move(name)) {}

  void emit() {
    collect_labels();
    o_ += fmt("void %s(WRC_CPU_PARAM) {\n  c.pc = 0x%08Xu;\n  WRC_FN_ENTRY(c, 0x%08Xu);\n",
              (name_.empty() ? fn_name(f_.start) : name_).c_str(), f_.start, f_.start);
    for (uint32_t pc = f_.start; pc < f_.body_end; pc += 4) {
      if (labels_.count(pc)) o_ += fmt("L_%08X:\n", pc);
      Insn in = an_.insn(pc);
      ++st_.instructions;
      emit_insn(in, pc);
    }
    // Code running past the body (no terminator) continues in the next function.
    Insn last = f_.body_end > f_.start ? an_.insn(f_.body_end - 4) : Insn{};
    if (!terminates(last)) {
      ++st_.fallthroughs;
      auto next = an_.funcs.upper_bound(f_.start);
      if (next != an_.funcs.end() && next->first == f_.end)
        o_ += fmt("  %s(c); return;  // falls through\n", fn_name(next->first).c_str());
      else
        o_ += fmt("  invalid_insn(c, 0x%08Xu, 0);  // runs off the end of the function\n", f_.end);
    }
    o_ += "}\n\n";
  }

 private:
  const Analysis& an_;
  const Function& f_;
  std::string& o_;
  CodegenStats& st_;
  bool poll_;
  std::string name_;  // emitted name (default f_<addr>)
  std::set<uint32_t> labels_;
  std::map<uint32_t, const JumpTable*> tables_;

  bool inside(uint32_t t) const { return t >= f_.start && t < f_.body_end; }
  bool is_start(uint32_t t) const { return an_.funcs.count(t) != 0; }

  static bool terminates(const Insn& in) {
    if (in.op == Op::b && !in.lk()) return true;
    if ((in.op == Op::bclr || in.op == Op::bcctr) && in.rD() == 20 && !in.lk()) return true;
    if (in.op == Op::rfi) return true;
    if (in.op == Op::tw && in.rD() == 31) return true;
    return false;
  }
  static uint32_t target(const Insn& in, uint32_t pc) {
    if (in.op == Op::b) return in.aa() ? uint32_t(in.li()) : pc + in.li();
    return in.aa() ? uint32_t(in.bd()) : pc + in.bd();
  }

  void collect_labels() {
    for (auto& t : an_.tables)
      if (t.bctr >= f_.start && t.bctr < f_.body_end) tables_[t.bctr] = &t;
    for (uint32_t pc = f_.start; pc < f_.body_end; pc += 4) {
      Insn in = an_.insn(pc);
      if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) {
        uint32_t t = target(in, pc);
        if (inside(t) && !(t != f_.start && is_start(t))) labels_.insert(t);
      }
    }
    for (auto& [pc, t] : tables_)
      for (uint32_t x : t->targets)
        if (inside(x)) labels_.insert(x);
  }

  // Condition for bc / bclr / bcctr. Emits the CTR decrement (if any) before the test.
  std::string cond(const Insn& in) {
    uint32_t bo = in.rD(), bi = in.rA();
    std::string ctr_part, cr_part;
    if (!(bo & 4)) {
      o_ += "  c.ctr -= 1;\n";
      ctr_part = (bo & 2) ? "c.ctr == 0" : "c.ctr != 0";
    }
    if (!(bo & 16)) cr_part = fmt("%scrbit(c, %u)", (bo & 8) ? "" : "!", bi);
    if (ctr_part.empty() && cr_part.empty()) return "";
    if (ctr_part.empty()) return cr_part;
    if (cr_part.empty()) return ctr_part;
    return "(" + ctr_part + ") && " + cr_part;
  }

  // Jump to a guest address from this function: internal goto, or a tail call.
  std::string jump_to(uint32_t t, uint32_t from = 0) {
    if (inside(t) && !(t != f_.start && is_start(t))) {
      // Loop back-edge: interrupt safe point (one relaxed load + branch when nothing is pending).
      if (poll_ && from && t <= from) return fmt("{ WRC_POLL(c); goto L_%08X; }", t);
      return fmt("goto L_%08X;", t);
    }
    if (is_start(t)) {
      ++st_.tail_calls;
      return fmt("{ %s(c); return; }", fn_name(t).c_str());
    }
    return fmt("{ dispatch(c, 0x%08Xu); return; }", t);  // not a known start: loud at run time
  }

  void emit_branch(const Insn& in, uint32_t pc) {
    switch (in.op) {
      case Op::b: {
        uint32_t t = target(in, pc);
        if (in.lk()) {
          o_ += fmt("  c.lr = 0x%08Xu; WRC_CALL(c, 0x%08Xu, %s);\n", pc + 4, pc + 4,
                    is_start(t) ? fn_name(t).c_str() : "/*not a start*/ invalid_target");
        } else {
          o_ += "  " + jump_to(t, pc) + "\n";
        }
        return;
      }
      case Op::bc: {
        uint32_t t = target(in, pc);
        std::string c = cond(in);
        if (in.lk()) {
          o_ += fmt("  if (%s) { c.lr = 0x%08Xu; WRC_CALL(c, 0x%08Xu, %s); }\n", c.empty() ? "true" : c.c_str(),
                    pc + 4, pc + 4, fn_name(t).c_str());
        } else if (c.empty()) {
          o_ += "  " + jump_to(t, pc) + "\n";
        } else {
          o_ += fmt("  if (%s) %s\n", c.c_str(), jump_to(t, pc).c_str());
        }
        return;
      }
      case Op::bclr: {
        std::string c = cond(in);
        if (in.lk()) {
          ++st_.indirect_calls;
          o_ += fmt("  if (%s) { uint32_t t = c.lr; c.lr = 0x%08Xu; push_ret_if_dev(c, 0x%08Xu); dispatch(c, t); }\n",
                    c.empty() ? "true" : c.c_str(), pc + 4, pc + 4);
        } else if (c.empty()) {
          o_ += fmt("  WRC_RET(c, 0x%08Xu);\n", pc);
        } else {
          o_ += fmt("  if (%s) WRC_RET(c, 0x%08Xu);\n", c.c_str(), pc);
        }
        return;
      }
      case Op::bcctr: {
        std::string c = cond(in);
        auto tb = tables_.find(pc);
        if (in.lk()) {
          ++st_.indirect_calls;
          o_ += fmt("  if (%s) { c.lr = 0x%08Xu; push_ret_if_dev(c, 0x%08Xu); dispatch(c, c.ctr); }\n",
                    c.empty() ? "true" : c.c_str(), pc + 4, pc + 4);
        } else if (tb != tables_.end()) {
          ++st_.switch_tables;
          if (!c.empty()) o_ += fmt("  if (%s)\n", c.c_str());
          o_ += "  switch (c.ctr) {\n";
          std::set<uint32_t> done;
          for (uint32_t t : tb->second->targets)
            if (done.insert(t).second) o_ += fmt("    case 0x%08Xu: %s\n", t, jump_to(t).c_str());
          o_ += fmt("    default: unresolved_switch(c, 0x%08Xu, c.ctr);\n  }\n", pc);
        } else {
          ++st_.indirect_jumps;
          o_ += fmt("  if (%s) { dispatch(c, c.ctr); return; }\n", c.empty() ? "true" : c.c_str());
        }
        return;
      }
      default: return;
    }
  }

  // NaN-aware expressions (see guest.h fixnan / fneg_result).
  static std::string nan2(const std::string& e, const std::string& a, const std::string& b) {
    return "fixnan(" + e + ", " + a + ", " + b + ", " + b + ")";
  }
  // a * c +/- b, fused; `single` rounds c to 25 bits; `neg` = fnm* forms (NaN sign kept).
  static std::string madd(const std::string& a, const std::string& c, const std::string& b, bool single, bool sub,
                          bool neg) {
    std::string cc = single ? "force25(" + c + ")" : c;
    // Single forms round once to single (fma_single); double forms use the host's fused fma.
    std::string e = std::string(single ? "fma_single(" : "std::fma(") + a + ", " + cc + ", " + (sub ? "-" : "") + b + ")";
    return std::string(neg ? "fneg_result(" : "fixnan(") + e + ", " + a + ", " + b + ", " + c + ")";
  }

  void rc(const Insn& in, const std::string& v) {
    if (in.rc()) o_ += "  rc0(c, " + v + ");\n";
  }

  // Single-precision scalar result: rounded, written to both slots (Broadway with HID2[PSE]).
  void fs_result(const Insn& in, const std::string& expr) {
    o_ += fmt("  { double t = round_single(%s); c.f[%u].ps0 = t; c.f[%u].ps1 = t; }\n", expr.c_str(), in.rD(), in.rD());
    if (in.rc()) o_ += "  fpscr_cr1(c);\n";
  }
  void fd_result(const Insn& in, const std::string& expr) {
    o_ += fmt("  c.f[%u].ps0 = %s;\n", in.rD(), expr.c_str());
    if (in.rc()) o_ += "  fpscr_cr1(c);\n";
  }
  // Paired-single result: both lanes computed from the inputs before either is written.
  void ps_result(const Insn& in, const std::string& e0, const std::string& e1, bool round = true) {
    if (round)
      o_ += fmt("  { double t0 = round_single(%s), t1 = round_single(%s); c.f[%u].ps0 = t0; c.f[%u].ps1 = t1; }\n",
                e0.c_str(), e1.c_str(), in.rD(), in.rD());
    else
      o_ += fmt("  { double t0 = %s, t1 = %s; c.f[%u].ps0 = t0; c.f[%u].ps1 = t1; }\n", e0.c_str(), e1.c_str(),
                in.rD(), in.rD());
    if (in.rc()) o_ += "  fpscr_cr1(c);\n";
  }

  void emit_insn(const Insn& in, uint32_t pc) {
    const uint32_t D = in.rD(), A = in.rA(), B = in.rB(), C = in.rC();
    auto line = [&](const std::string& s) { o_ += "  " + s + "\n"; };
    switch (in.op) {
      case Op::Invalid: line(fmt("invalid_insn(c, 0x%08Xu, 0x%08Xu);", pc, in.w)); return;
      case Op::b: case Op::bc: case Op::bclr: case Op::bcctr: emit_branch(in, pc); return;

      // ---- integer arithmetic ----
      case Op::addi:
        line(A ? fmt("c.r[%u] = c.r[%u] + 0x%08Xu;", D, A, uint32_t(in.simm())) : fmt("c.r[%u] = 0x%08Xu;", D, uint32_t(in.simm())));
        return;
      case Op::addis:
        line(A ? fmt("c.r[%u] = c.r[%u] + 0x%08Xu;", D, A, in.uimm() << 16) : fmt("c.r[%u] = 0x%08Xu;", D, in.uimm() << 16));
        return;
      case Op::addic: case Op::addic_:
        line(fmt("c.r[%u] = addc(c, c.r[%u], 0x%08Xu, 0);", D, A, uint32_t(in.simm())));
        if (in.op == Op::addic_) line(fmt("rc0(c, c.r[%u]);", D));
        return;
      case Op::subfic: line(fmt("c.r[%u] = addc(c, ~c.r[%u], 0x%08Xu, 1);", D, A, uint32_t(in.simm()))); return;
      case Op::mulli: line(fmt("c.r[%u] = uint32_t(int32_t(c.r[%u]) * %d);", D, A, in.simm())); return;
      case Op::add: case Op::subf: case Op::addc: case Op::subfc: case Op::adde: case Op::subfe: case Op::addze:
      case Op::subfze: case Op::addme: case Op::subfme: case Op::neg: {
        std::string a, b, cin;
        bool carry = true;
        switch (in.op) {
          case Op::add: a = R(A); b = R(B); cin = "0"; carry = false; break;
          case Op::subf: a = "~" + R(A); b = R(B); cin = "1"; carry = false; break;
          case Op::addc: a = R(A); b = R(B); cin = "0"; break;
          case Op::subfc: a = "~" + R(A); b = R(B); cin = "1"; break;
          case Op::adde: a = R(A); b = R(B); cin = "c.xer_ca"; break;
          case Op::subfe: a = "~" + R(A); b = R(B); cin = "c.xer_ca"; break;
          case Op::addze: a = R(A); b = "0u"; cin = "c.xer_ca"; break;
          case Op::subfze: a = "~" + R(A); b = "0u"; cin = "c.xer_ca"; break;
          case Op::addme: a = R(A); b = "0xFFFFFFFFu"; cin = "c.xer_ca"; break;
          case Op::subfme: a = "~" + R(A); b = "0xFFFFFFFFu"; cin = "c.xer_ca"; break;
          default: a = "~" + R(A); b = "0u"; cin = "1"; carry = false; break;  // neg
        }
        o_ += fmt("  { uint32_t a = %s, b = %s, r;\n", a.c_str(), b.c_str());
        if (carry) o_ += fmt("    r = addc(c, a, b, %s);\n", cin.c_str());
        else o_ += fmt("    r = a + b + %s;\n", cin.c_str());
        // Signed overflow of a + b + cin: operands of equal sign, result of the other sign.
        if (in.oe()) o_ += "    set_ov(c, add_ov(a, b, r));\n";
        o_ += fmt("    c.r[%u] = r; }\n", D);
        rc(in, R(D));
        return;
      }
      case Op::mullw:
        if (in.oe()) line(fmt("{ int64_t p = int64_t(int32_t(c.r[%u])) * int32_t(c.r[%u]); set_ov(c, p != int32_t(p)); c.r[%u] = uint32_t(p); }", A, B, D));
        else line(fmt("c.r[%u] = c.r[%u] * c.r[%u];", D, A, B));
        rc(in, R(D));
        return;
      case Op::mulhw: line(fmt("c.r[%u] = uint32_t((int64_t(int32_t(c.r[%u])) * int32_t(c.r[%u])) >> 32);", D, A, B)); rc(in, R(D)); return;
      case Op::mulhwu: line(fmt("c.r[%u] = uint32_t((uint64_t(c.r[%u]) * c.r[%u]) >> 32);", D, A, B)); rc(in, R(D)); return;
      case Op::divw: line(fmt("c.r[%u] = divw(c, c.r[%u], c.r[%u], %s);", D, A, B, in.oe() ? "true" : "false")); rc(in, R(D)); return;
      case Op::divwu: line(fmt("c.r[%u] = divwu(c, c.r[%u], c.r[%u], %s);", D, A, B, in.oe() ? "true" : "false")); rc(in, R(D)); return;

      // ---- compare ----
      case Op::cmpi: line(fmt("cmp_s(c, %u, int32_t(c.r[%u]), %d);", in.crfD(), A, in.simm())); return;
      case Op::cmpli: line(fmt("cmp_u(c, %u, c.r[%u], 0x%Xu);", in.crfD(), A, in.uimm())); return;
      case Op::cmp: line(fmt("cmp_s(c, %u, int32_t(c.r[%u]), int32_t(c.r[%u]));", in.crfD(), A, B)); return;
      case Op::cmpl: line(fmt("cmp_u(c, %u, c.r[%u], c.r[%u]);", in.crfD(), A, B)); return;

      // ---- logical / rotate / shift (rA = f(rS)) ----
      case Op::ori: line(fmt("c.r[%u] = c.r[%u] | 0x%Xu;", A, D, in.uimm())); return;
      case Op::oris: line(fmt("c.r[%u] = c.r[%u] | 0x%Xu;", A, D, in.uimm() << 16)); return;
      case Op::xori: line(fmt("c.r[%u] = c.r[%u] ^ 0x%Xu;", A, D, in.uimm())); return;
      case Op::xoris: line(fmt("c.r[%u] = c.r[%u] ^ 0x%Xu;", A, D, in.uimm() << 16)); return;
      case Op::andi_: line(fmt("c.r[%u] = c.r[%u] & 0x%Xu;", A, D, in.uimm())); line(fmt("rc0(c, c.r[%u]);", A)); return;
      case Op::andis_: line(fmt("c.r[%u] = c.r[%u] & 0x%Xu;", A, D, in.uimm() << 16)); line(fmt("rc0(c, c.r[%u]);", A)); return;
      case Op::and_: line(fmt("c.r[%u] = c.r[%u] & c.r[%u];", A, D, B)); rc(in, R(A)); return;
      case Op::or_: line(fmt("c.r[%u] = c.r[%u] | c.r[%u];", A, D, B)); rc(in, R(A)); return;
      case Op::xor_: line(fmt("c.r[%u] = c.r[%u] ^ c.r[%u];", A, D, B)); rc(in, R(A)); return;
      case Op::nand: line(fmt("c.r[%u] = ~(c.r[%u] & c.r[%u]);", A, D, B)); rc(in, R(A)); return;
      case Op::nor: line(fmt("c.r[%u] = ~(c.r[%u] | c.r[%u]);", A, D, B)); rc(in, R(A)); return;
      case Op::eqv: line(fmt("c.r[%u] = ~(c.r[%u] ^ c.r[%u]);", A, D, B)); rc(in, R(A)); return;
      case Op::andc: line(fmt("c.r[%u] = c.r[%u] & ~c.r[%u];", A, D, B)); rc(in, R(A)); return;
      case Op::orc: line(fmt("c.r[%u] = c.r[%u] | ~c.r[%u];", A, D, B)); rc(in, R(A)); return;
      case Op::extsb: line(fmt("c.r[%u] = uint32_t(int32_t(int8_t(c.r[%u])));", A, D)); rc(in, R(A)); return;
      case Op::extsh: line(fmt("c.r[%u] = uint32_t(int32_t(int16_t(c.r[%u])));", A, D)); rc(in, R(A)); return;
      case Op::cntlzw: line(fmt("c.r[%u] = cntlzw(c.r[%u]);", A, D)); rc(in, R(A)); return;
      case Op::rlwinm:
        line(fmt("c.r[%u] = rotl(c.r[%u], %u) & 0x%08Xu;", A, D, B, mask(C, in.me())));
        rc(in, R(A));
        return;
      case Op::rlwnm:
        line(fmt("c.r[%u] = rotl(c.r[%u], c.r[%u]) & 0x%08Xu;", A, D, B, mask(C, in.me())));
        rc(in, R(A));
        return;
      case Op::rlwimi: {
        uint32_t m = mask(C, in.me());
        line(fmt("c.r[%u] = (rotl(c.r[%u], %u) & 0x%08Xu) | (c.r[%u] & 0x%08Xu);", A, D, B, m, A, ~m));
        rc(in, R(A));
        return;
      }
      case Op::slw: line(fmt("c.r[%u] = (c.r[%u] & 0x20) ? 0u : (c.r[%u] << (c.r[%u] & 31));", A, B, D, B)); rc(in, R(A)); return;
      case Op::srw: line(fmt("c.r[%u] = (c.r[%u] & 0x20) ? 0u : (c.r[%u] >> (c.r[%u] & 31));", A, B, D, B)); rc(in, R(A)); return;
      case Op::sraw: line(fmt("c.r[%u] = sraw(c, c.r[%u], c.r[%u] & 0x3F);", A, D, B)); rc(in, R(A)); return;
      case Op::srawi: line(fmt("c.r[%u] = sraw(c, c.r[%u], %u);", A, D, B)); rc(in, R(A)); return;

      // ---- loads / stores ----
      case Op::lwz: line(fmt("c.r[%u] = rd32(c, %s);", D, ea_d(in).c_str())); return;
      case Op::lhz: line(fmt("c.r[%u] = rd16(c, %s);", D, ea_d(in).c_str())); return;
      case Op::lha: line(fmt("c.r[%u] = uint32_t(int32_t(int16_t(rd16(c, %s))));", D, ea_d(in).c_str())); return;
      case Op::lbz: line(fmt("c.r[%u] = rd8(c, %s);", D, ea_d(in).c_str())); return;
      case Op::stw: line(fmt("wr32(c, %s, c.r[%u]);", ea_d(in).c_str(), D)); return;
      case Op::sth: line(fmt("wr16(c, %s, uint16_t(c.r[%u]));", ea_d(in).c_str(), D)); return;
      case Op::stb: line(fmt("wr8(c, %s, uint8_t(c.r[%u]));", ea_d(in).c_str(), D)); return;
      case Op::lwzu: case Op::lhzu: case Op::lhau: case Op::lbzu: {
        const char* ld = in.op == Op::lwzu ? "rd32(c, ea)" : in.op == Op::lbzu ? "rd8(c, ea)"
                       : in.op == Op::lhzu ? "rd16(c, ea)" : "uint32_t(int32_t(int16_t(rd16(c, ea))))";
        line(fmt("{ uint32_t ea = c.r[%u] + 0x%08Xu; c.r[%u] = %s; c.r[%u] = ea; }", A, uint32_t(in.simm()), D, ld, A));
        return;
      }
      case Op::stwu: case Op::sthu: case Op::stbu: {
        const char* st = in.op == Op::stwu ? "wr32(c, ea, v)" : in.op == Op::sthu ? "wr16(c, ea, uint16_t(v))" : "wr8(c, ea, uint8_t(v))";
        line(fmt("{ uint32_t ea = c.r[%u] + 0x%08Xu, v = c.r[%u]; %s; c.r[%u] = ea; }", A, uint32_t(in.simm()), D, st, A));
        return;
      }
      case Op::lwzx: line(fmt("c.r[%u] = rd32(c, %s);", D, ea_x(in).c_str())); return;
      case Op::lhzx: line(fmt("c.r[%u] = rd16(c, %s);", D, ea_x(in).c_str())); return;
      case Op::lhax: line(fmt("c.r[%u] = uint32_t(int32_t(int16_t(rd16(c, %s))));", D, ea_x(in).c_str())); return;
      case Op::lbzx: line(fmt("c.r[%u] = rd8(c, %s);", D, ea_x(in).c_str())); return;
      case Op::lwbrx: line(fmt("c.r[%u] = bswap32(rd32(c, %s));", D, ea_x(in).c_str())); return;
      case Op::lhbrx: line(fmt("c.r[%u] = bswap16(rd16(c, %s));", D, ea_x(in).c_str())); return;
      case Op::stwx: line(fmt("wr32(c, %s, c.r[%u]);", ea_x(in).c_str(), D)); return;
      case Op::sthx: line(fmt("wr16(c, %s, uint16_t(c.r[%u]));", ea_x(in).c_str(), D)); return;
      case Op::stbx: line(fmt("wr8(c, %s, uint8_t(c.r[%u]));", ea_x(in).c_str(), D)); return;
      case Op::stwbrx: line(fmt("wr32(c, %s, bswap32(c.r[%u]));", ea_x(in).c_str(), D)); return;
      case Op::sthbrx: line(fmt("wr16(c, %s, bswap16(uint16_t(c.r[%u])));", ea_x(in).c_str(), D)); return;
      case Op::lwzux: case Op::lhzux: case Op::lhaux: case Op::lbzux: {
        const char* ld = in.op == Op::lwzux ? "rd32(c, ea)" : in.op == Op::lbzux ? "rd8(c, ea)"
                       : in.op == Op::lhzux ? "rd16(c, ea)" : "uint32_t(int32_t(int16_t(rd16(c, ea))))";
        line(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; c.r[%u] = %s; c.r[%u] = ea; }", A, B, D, ld, A));
        return;
      }
      case Op::stwux: case Op::sthux: case Op::stbux: {
        const char* st = in.op == Op::stwux ? "wr32(c, ea, v)" : in.op == Op::sthux ? "wr16(c, ea, uint16_t(v))" : "wr8(c, ea, uint8_t(v))";
        line(fmt("{ uint32_t ea = c.r[%u] + c.r[%u], v = c.r[%u]; %s; c.r[%u] = ea; }", A, B, D, st, A));
        return;
      }
      case Op::lmw: line(fmt("{ uint32_t ea = %s; for (uint32_t i = %u; i < 32; ++i, ea += 4) c.r[i] = rd32(c, ea); }", ea_d(in).c_str(), D)); return;
      case Op::stmw: line(fmt("{ uint32_t ea = %s; for (uint32_t i = %u; i < 32; ++i, ea += 4) wr32(c, ea, c.r[i]); }", ea_d(in).c_str(), D)); return;
      case Op::lswi: line(fmt("lswi(c, %u, %s, %u);", D, A ? R(A).c_str() : "0u", B ? B : 32)); return;
      case Op::stswi: line(fmt("stswi(c, %u, %s, %u);", D, A ? R(A).c_str() : "0u", B ? B : 32)); return;
      case Op::lswx: line(fmt("lswi(c, %u, %s, c.xer_bc);", D, ea_x(in).c_str())); return;
      case Op::stswx: line(fmt("stswi(c, %u, %s, c.xer_bc);", D, ea_x(in).c_str())); return;
      case Op::lwarx: line(fmt("{ uint32_t ea = %s; c.reserve = true; c.reserve_addr = ea; c.r[%u] = rd32(c, ea); }", ea_x(in).c_str(), D)); return;
      case Op::stwcx_:
        line(fmt("{ uint32_t ea = %s; if (c.reserve && c.reserve_addr == ea) { wr32(c, ea, c.r[%u]); c.crf[0] = uint8_t(2 | c.xer_so); } else c.crf[0] = c.xer_so; c.reserve = false; }", ea_x(in).c_str(), D));
        return;

      // ---- floating-point loads / stores ----
      case Op::lfs: line(fmt("{ double v = lfs_value(rd32(c, %s)); c.f[%u].ps0 = v; c.f[%u].ps1 = v; }", ea_d(in).c_str(), D, D)); return;
      case Op::lfsx: line(fmt("{ double v = lfs_value(rd32(c, %s)); c.f[%u].ps0 = v; c.f[%u].ps1 = v; }", ea_x(in).c_str(), D, D)); return;
      case Op::lfsu: line(fmt("{ uint32_t ea = c.r[%u] + 0x%08Xu; double v = lfs_value(rd32(c, ea)); c.f[%u].ps0 = v; c.f[%u].ps1 = v; c.r[%u] = ea; }", A, uint32_t(in.simm()), D, D, A)); return;
      case Op::lfsux: line(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; double v = lfs_value(rd32(c, ea)); c.f[%u].ps0 = v; c.f[%u].ps1 = v; c.r[%u] = ea; }", A, B, D, D, A)); return;
      case Op::lfd: line(fmt("c.f[%u].ps0 = bitsd(rd64(c, %s));", D, ea_d(in).c_str())); return;
      case Op::lfdx: line(fmt("c.f[%u].ps0 = bitsd(rd64(c, %s));", D, ea_x(in).c_str())); return;
      case Op::lfdu: line(fmt("{ uint32_t ea = c.r[%u] + 0x%08Xu; c.f[%u].ps0 = bitsd(rd64(c, ea)); c.r[%u] = ea; }", A, uint32_t(in.simm()), D, A)); return;
      case Op::lfdux: line(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; c.f[%u].ps0 = bitsd(rd64(c, ea)); c.r[%u] = ea; }", A, B, D, A)); return;
      case Op::stfs: line(fmt("wr32(c, %s, stfs_value(c.f[%u].ps0));", ea_d(in).c_str(), D)); return;
      case Op::stfsx: line(fmt("wr32(c, %s, stfs_value(c.f[%u].ps0));", ea_x(in).c_str(), D)); return;
      case Op::stfsu: line(fmt("{ uint32_t ea = c.r[%u] + 0x%08Xu; wr32(c, ea, stfs_value(c.f[%u].ps0)); c.r[%u] = ea; }", A, uint32_t(in.simm()), D, A)); return;
      case Op::stfsux: line(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; wr32(c, ea, stfs_value(c.f[%u].ps0)); c.r[%u] = ea; }", A, B, D, A)); return;
      case Op::stfd: line(fmt("wr64(c, %s, dbits(c.f[%u].ps0));", ea_d(in).c_str(), D)); return;
      case Op::stfdx: line(fmt("wr64(c, %s, dbits(c.f[%u].ps0));", ea_x(in).c_str(), D)); return;
      case Op::stfdu: line(fmt("{ uint32_t ea = c.r[%u] + 0x%08Xu; wr64(c, ea, dbits(c.f[%u].ps0)); c.r[%u] = ea; }", A, uint32_t(in.simm()), D, A)); return;
      case Op::stfdux: line(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; wr64(c, ea, dbits(c.f[%u].ps0)); c.r[%u] = ea; }", A, B, D, A)); return;
      case Op::stfiwx: line(fmt("wr32(c, %s, uint32_t(dbits(c.f[%u].ps0)));", ea_x(in).c_str(), D)); return;

      // ---- paired-single loads / stores ----
      case Op::psq_l: line(fmt("psq_load(c, %u, %s, %u, %u);", D, A ? fmt("c.r[%u] + 0x%08Xu", A, uint32_t(in.ps_d())).c_str() : fmt("0x%08Xu", uint32_t(in.ps_d())).c_str(), in.ps_w(), in.ps_i())); return;
      case Op::psq_st: line(fmt("psq_store(c, %u, %s, %u, %u);", D, A ? fmt("c.r[%u] + 0x%08Xu", A, uint32_t(in.ps_d())).c_str() : fmt("0x%08Xu", uint32_t(in.ps_d())).c_str(), in.ps_w(), in.ps_i())); return;
      case Op::psq_lu: line(fmt("{ uint32_t ea = c.r[%u] + 0x%08Xu; psq_load(c, %u, ea, %u, %u); c.r[%u] = ea; }", A, uint32_t(in.ps_d()), D, in.ps_w(), in.ps_i(), A)); return;
      case Op::psq_stu: line(fmt("{ uint32_t ea = c.r[%u] + 0x%08Xu; psq_store(c, %u, ea, %u, %u); c.r[%u] = ea; }", A, uint32_t(in.ps_d()), D, in.ps_w(), in.ps_i(), A)); return;
      case Op::psq_lx: line(fmt("psq_load(c, %u, %s, %u, %u);", D, ea_x(in).c_str(), in.psx_w(), in.psx_i())); return;
      case Op::psq_stx: line(fmt("psq_store(c, %u, %s, %u, %u);", D, ea_x(in).c_str(), in.psx_w(), in.psx_i())); return;
      case Op::psq_lux: line(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; psq_load(c, %u, ea, %u, %u); c.r[%u] = ea; }", A, B, D, in.psx_w(), in.psx_i(), A)); return;
      case Op::psq_stux: line(fmt("{ uint32_t ea = c.r[%u] + c.r[%u]; psq_store(c, %u, ea, %u, %u); c.r[%u] = ea; }", A, B, D, in.psx_w(), in.psx_i(), A)); return;

      // ---- floating point arithmetic: single (both slots), double (ps0) ----
      // NaN results follow PowerPC rules (fixnan / fneg_result: operand priority frA, frB, frC).
      case Op::fadds: fs_result(in, nan2(F0(A) + " + " + F0(B), F0(A), F0(B))); return;
      case Op::fsubs: fs_result(in, nan2(F0(A) + " - " + F0(B), F0(A), F0(B))); return;
      case Op::fmuls: fs_result(in, nan2(F0(A) + " * force25(" + F0(C) + ")", F0(A), F0(C))); return;
      case Op::fdivs: fs_result(in, nan2(F0(A) + " / " + F0(B), F0(A), F0(B))); return;
      case Op::fmadds: fs_result(in, madd(F0(A), F0(C), F0(B), true, false, false)); return;
      case Op::fmsubs: fs_result(in, madd(F0(A), F0(C), F0(B), true, true, false)); return;
      case Op::fnmadds: fs_result(in, madd(F0(A), F0(C), F0(B), true, false, true)); return;
      case Op::fnmsubs: fs_result(in, madd(F0(A), F0(C), F0(B), true, true, true)); return;
      case Op::fres:
        o_ += fmt("  { double t = fres_estimate(c.f[%u].ps0); c.f[%u].ps0 = t; c.f[%u].ps1 = t; }\n", B, D, D);
        if (in.rc()) line("fpscr_cr1(c);");
        return;
      case Op::fadd: fd_result(in, nan2(F0(A) + " + " + F0(B), F0(A), F0(B))); return;
      case Op::fsub: fd_result(in, nan2(F0(A) + " - " + F0(B), F0(A), F0(B))); return;
      case Op::fmul: fd_result(in, nan2(F0(A) + " * " + F0(C), F0(A), F0(C))); return;
      case Op::fdiv: fd_result(in, nan2(F0(A) + " / " + F0(B), F0(A), F0(B))); return;
      case Op::fmadd: fd_result(in, madd(F0(A), F0(C), F0(B), false, false, false)); return;
      case Op::fmsub: fd_result(in, madd(F0(A), F0(C), F0(B), false, true, false)); return;
      case Op::fnmadd: fd_result(in, madd(F0(A), F0(C), F0(B), false, false, true)); return;
      case Op::fnmsub: fd_result(in, madd(F0(A), F0(C), F0(B), false, true, true)); return;
      case Op::frsqrte: fd_result(in, "frsqrte_estimate(" + F0(B) + ")"); return;
      case Op::fsel: fd_result(in, "(" + F0(A) + " >= 0.0 ? " + F0(C) + " : " + F0(B) + ")"); return;
      case Op::frsp: fs_result(in, F0(B)); return;
      case Op::fctiw: fd_result(in, fmt("bitsd(fctiw(c, c.f[%u].ps0, false))", B)); return;
      case Op::fctiwz: fd_result(in, fmt("bitsd(fctiw(c, c.f[%u].ps0, true))", B)); return;
      case Op::fmr: fd_result(in, F0(B)); return;
      case Op::fneg: fd_result(in, fmt("bitsd(dbits(c.f[%u].ps0) ^ 0x8000000000000000ull)", B)); return;
      case Op::fabs: fd_result(in, fmt("bitsd(dbits(c.f[%u].ps0) & 0x7FFFFFFFFFFFFFFFull)", B)); return;
      case Op::fnabs: fd_result(in, fmt("bitsd(dbits(c.f[%u].ps0) | 0x8000000000000000ull)", B)); return;
      case Op::fcmpu: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps0, c.f[%u].ps0, false);", in.crfD(), A, B)); return;
      case Op::fcmpo: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps0, c.f[%u].ps0, true);", in.crfD(), A, B)); return;
      case Op::mffs: fd_result(in, "bitsd(0xFFF8000000000000ull | c.fpscr)"); return;
      case Op::mtfsf: {
        uint32_t fm = in.bits(7, 14), m = 0;
        for (int i = 0; i < 8; ++i)
          if (fm & (0x80u >> i)) m |= 0xF0000000u >> (4 * i);
        line(fmt("c.fpscr = (c.fpscr & 0x%08Xu) | (uint32_t(dbits(c.f[%u].ps0)) & 0x%08Xu); fpscr_changed(c);", ~m, B, m));
        if (in.rc()) line("fpscr_cr1(c);");
        return;
      }
      case Op::mtfsfi: {
        uint32_t sh = 28 - 4 * in.crfD();
        line(fmt("c.fpscr = (c.fpscr & 0x%08Xu) | (0x%Xu << %u); fpscr_changed(c);", ~(0xFu << sh), in.bits(16, 19), sh));
        if (in.rc()) line("fpscr_cr1(c);");
        return;
      }
      case Op::mtfsb0: line(fmt("c.fpscr &= ~0x%08Xu; fpscr_changed(c);", 0x80000000u >> D)); if (in.rc()) line("fpscr_cr1(c);"); return;
      case Op::mtfsb1: line(fmt("c.fpscr |= 0x%08Xu; fpscr_changed(c);", 0x80000000u >> D)); if (in.rc()) line("fpscr_cr1(c);"); return;
      case Op::mcrfs: {
        uint32_t sh = 28 - 4 * in.crfS();
        // Exception bits of the copied field are cleared (FX, OX, UX, ZX, XX, VX*); FEX / VX are summaries.
        line(fmt("c.crf[%u] = uint8_t((c.fpscr >> %u) & 15); c.fpscr &= ~(0x%08Xu & 0x9FF80700u);", in.crfD(), sh, 0xFu << sh));
        return;
      }

      // ---- paired singles ----
      case Op::ps_add: ps_result(in, nan2(F0(A) + " + " + F0(B), F0(A), F0(B)), nan2(F1(A) + " + " + F1(B), F1(A), F1(B))); return;
      case Op::ps_sub: ps_result(in, nan2(F0(A) + " - " + F0(B), F0(A), F0(B)), nan2(F1(A) + " - " + F1(B), F1(A), F1(B))); return;
      case Op::ps_mul: ps_result(in, nan2(F0(A) + " * force25(" + F0(C) + ")", F0(A), F0(C)), nan2(F1(A) + " * force25(" + F1(C) + ")", F1(A), F1(C))); return;
      case Op::ps_div: ps_result(in, nan2(F0(A) + " / " + F0(B), F0(A), F0(B)), nan2(F1(A) + " / " + F1(B), F1(A), F1(B))); return;
      case Op::ps_madd: ps_result(in, madd(F0(A), F0(C), F0(B), true, false, false), madd(F1(A), F1(C), F1(B), true, false, false)); return;
      case Op::ps_msub: ps_result(in, madd(F0(A), F0(C), F0(B), true, true, false), madd(F1(A), F1(C), F1(B), true, true, false)); return;
      case Op::ps_nmadd: ps_result(in, madd(F0(A), F0(C), F0(B), true, false, true), madd(F1(A), F1(C), F1(B), true, false, true)); return;
      case Op::ps_nmsub: ps_result(in, madd(F0(A), F0(C), F0(B), true, true, true), madd(F1(A), F1(C), F1(B), true, true, true)); return;
      case Op::ps_muls0: ps_result(in, nan2(F0(A) + " * force25(" + F0(C) + ")", F0(A), F0(C)), nan2(F1(A) + " * force25(" + F0(C) + ")", F1(A), F0(C))); return;
      case Op::ps_muls1: ps_result(in, nan2(F0(A) + " * force25(" + F1(C) + ")", F0(A), F1(C)), nan2(F1(A) + " * force25(" + F1(C) + ")", F1(A), F1(C))); return;
      case Op::ps_madds0: ps_result(in, madd(F0(A), F0(C), F0(B), true, false, false), madd(F1(A), F0(C), F1(B), true, false, false)); return;
      case Op::ps_madds1: ps_result(in, madd(F0(A), F1(C), F0(B), true, false, false), madd(F1(A), F1(C), F1(B), true, false, false)); return;
      case Op::ps_sum0: ps_result(in, nan2(F0(A) + " + " + F1(B), F0(A), F1(B)), "round_single(" + F1(C) + ")"); return;
      case Op::ps_sum1: ps_result(in, "round_single(" + F0(C) + ")", nan2(F0(A) + " + " + F1(B), F0(A), F1(B))); return;
      case Op::ps_sel: ps_result(in, "(" + F0(A) + " >= 0.0 ? " + F0(C) + " : " + F0(B) + ")", "(" + F1(A) + " >= 0.0 ? " + F1(C) + " : " + F1(B) + ")", false); return;
      case Op::ps_res: ps_result(in, "fres_estimate(" + F0(B) + ")", "fres_estimate(" + F1(B) + ")", false); return;
      case Op::ps_rsqrte: ps_result(in, "round_single(frsqrte_estimate(" + F0(B) + "))", "round_single(frsqrte_estimate(" + F1(B) + "))", false); return;
      case Op::ps_mr: ps_result(in, F0(B), F1(B), false); return;
      case Op::ps_neg: ps_result(in, fmt("bitsd(dbits(c.f[%u].ps0) ^ 0x8000000000000000ull)", B), fmt("bitsd(dbits(c.f[%u].ps1) ^ 0x8000000000000000ull)", B), false); return;
      case Op::ps_abs: ps_result(in, fmt("bitsd(dbits(c.f[%u].ps0) & 0x7FFFFFFFFFFFFFFFull)", B), fmt("bitsd(dbits(c.f[%u].ps1) & 0x7FFFFFFFFFFFFFFFull)", B), false); return;
      case Op::ps_nabs: ps_result(in, fmt("bitsd(dbits(c.f[%u].ps0) | 0x8000000000000000ull)", B), fmt("bitsd(dbits(c.f[%u].ps1) | 0x8000000000000000ull)", B), false); return;
      case Op::ps_merge00: ps_result(in, F0(A), F0(B), false); return;
      case Op::ps_merge01: ps_result(in, F0(A), F1(B), false); return;
      case Op::ps_merge10: ps_result(in, F1(A), F0(B), false); return;
      case Op::ps_merge11: ps_result(in, F1(A), F1(B), false); return;
      case Op::ps_cmpu0: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps0, c.f[%u].ps0, false);", in.crfD(), A, B)); return;
      case Op::ps_cmpo0: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps0, c.f[%u].ps0, true);", in.crfD(), A, B)); return;
      case Op::ps_cmpu1: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps1, c.f[%u].ps1, false);", in.crfD(), A, B)); return;
      case Op::ps_cmpo1: line(fmt("c.crf[%u] = fcmp(c, c.f[%u].ps1, c.f[%u].ps1, true);", in.crfD(), A, B)); return;

      // ---- condition register ----
      case Op::mcrf: line(fmt("c.crf[%u] = c.crf[%u];", in.crfD(), in.crfS())); return;
      case Op::crand: line(fmt("set_crbit(c, %u, crbit(c, %u) & crbit(c, %u));", D, A, B)); return;
      case Op::cror: line(fmt("set_crbit(c, %u, crbit(c, %u) | crbit(c, %u));", D, A, B)); return;
      case Op::crxor: line(fmt("set_crbit(c, %u, crbit(c, %u) ^ crbit(c, %u));", D, A, B)); return;
      case Op::crnand: line(fmt("set_crbit(c, %u, !(crbit(c, %u) & crbit(c, %u)));", D, A, B)); return;
      case Op::crnor: line(fmt("set_crbit(c, %u, !(crbit(c, %u) | crbit(c, %u)));", D, A, B)); return;
      case Op::creqv: line(fmt("set_crbit(c, %u, !(crbit(c, %u) ^ crbit(c, %u)));", D, A, B)); return;
      case Op::crandc: line(fmt("set_crbit(c, %u, crbit(c, %u) & !crbit(c, %u));", D, A, B)); return;
      case Op::crorc: line(fmt("set_crbit(c, %u, crbit(c, %u) | !crbit(c, %u));", D, A, B)); return;
      case Op::mfcr: line(fmt("c.r[%u] = get_cr(c);", D)); return;
      case Op::mtcrf: line(fmt("set_cr_masked(c, c.r[%u], 0x%02Xu);", D, in.bits(12, 19))); return;
      case Op::mcrxr: line(fmt("c.crf[%u] = uint8_t((c.xer_so << 3) | (c.xer_ov << 2) | (c.xer_ca << 1)); c.xer_so = c.xer_ov = c.xer_ca = 0;", in.crfD())); return;

      // ---- special registers / system ----
      case Op::mfspr:
        switch (in.spr()) {
          case 8: line(fmt("c.r[%u] = c.lr;", D)); return;
          case 9: line(fmt("c.r[%u] = c.ctr;", D)); return;
          case 1: line(fmt("c.r[%u] = get_xer(c);", D)); return;
          default:
            if (in.spr() >= 912 && in.spr() <= 919) line(fmt("c.r[%u] = c.gqr[%u];", D, in.spr() - 912));
            else line(fmt("c.r[%u] = mfspr(c, %u);", D, in.spr()));
            return;
        }
      case Op::mtspr:
        switch (in.spr()) {
          case 8: line(fmt("c.lr = c.r[%u];", D)); return;
          case 9: line(fmt("c.ctr = c.r[%u];", D)); return;
          case 1: line(fmt("set_xer(c, c.r[%u]);", D)); return;
          default:
            if (in.spr() >= 912 && in.spr() <= 919) line(fmt("c.gqr[%u] = c.r[%u];", in.spr() - 912, D));
            else line(fmt("mtspr(c, %u, c.r[%u]);", in.spr(), D));
            return;
        }
      case Op::mftb: line(fmt("c.r[%u] = mftb(c, %u);", D, in.spr())); return;
      case Op::mfmsr: line(fmt("c.r[%u] = c.msr;", D)); return;
      case Op::mtmsr: line(fmt("mtmsr(c, c.r[%u]);", D)); return;
      case Op::mfsr: line(fmt("c.r[%u] = mfspr(c, 0x10000u | %u);", D, in.bits(12, 15))); return;
      case Op::mtsr: line(fmt("mtspr(c, 0x10000u | %u, c.r[%u]);", in.bits(12, 15), D)); return;
      case Op::mfsrin: line(fmt("c.r[%u] = mfspr(c, 0x10000u | (c.r[%u] >> 28));", D, B)); return;
      case Op::mtsrin: line(fmt("mtspr(c, 0x10000u | (c.r[%u] >> 28), c.r[%u]);", B, D)); return;
      case Op::sc: line(fmt("sc(c, 0x%08Xu);", pc)); return;
      case Op::rfi: line(fmt("rfi(c, 0x%08Xu); WRC_RET(c, 0x%08Xu);", pc, pc)); return;  // runtime checks SRR0 == LR
      case Op::twi: case Op::tw: {
        uint32_t to = D;
        std::string b = in.op == Op::twi ? fmt("0x%08Xu", uint32_t(in.simm())) : R(B);
        if (to == 31) {
          line(fmt("trap(c, 0x%08Xu);", pc));
          return;
        }
        std::string conds;
        auto add = [&](const std::string& s) { conds += (conds.empty() ? "" : " || ") + s; };
        if (to & 16) add(fmt("int32_t(c.r[%u]) < int32_t(%s)", A, b.c_str()));
        if (to & 8) add(fmt("int32_t(c.r[%u]) > int32_t(%s)", A, b.c_str()));
        if (to & 4) add(fmt("c.r[%u] == %s", A, b.c_str()));
        if (to & 2) add(fmt("c.r[%u] < %s", A, b.c_str()));
        if (to & 1) add(fmt("c.r[%u] > %s", A, b.c_str()));
        if (!conds.empty()) line(fmt("if (%s) trap(c, 0x%08Xu);", conds.c_str(), pc));
        return;
      }
      case Op::sync: case Op::isync: case Op::eieio: case Op::dcbst: case Op::dcbf: case Op::dcbi: case Op::dcbt:
      case Op::dcbtst: case Op::tlbie: case Op::tlbsync:
        return;  // no effect on a coherent host
      case Op::dcbz: line(fmt("dcbz(c, %s);", ea_x(in).c_str())); return;
      case Op::dcbz_l: line(fmt("dcbz_l(c, %s);", ea_x(in).c_str())); return;
      case Op::icbi: line(fmt("icbi(c, %s);", ea_x(in).c_str())); return;
      case Op::eciwx: case Op::ecowx: line(fmt("invalid_insn(c, 0x%08Xu, 0x%08Xu);", pc, in.w)); return;
      default: line(fmt("invalid_insn(c, 0x%08Xu, 0x%08Xu);  // no translation", pc, in.w)); return;
    }
  }
};

const char* kPrelude =
    "// Generated by wrc_recomp from your own main.dol. Do not edit, do not commit.\n"
    "#include \"cpu/guest.h\"\n"
    "#include \"funcs.h\"\n"
    "namespace wrc {\n"
    "void lswi(CPU& c, uint32_t rd, uint32_t ea, uint32_t n);\n"
    "void stswi(CPU& c, uint32_t rs, uint32_t ea, uint32_t n);\n"
    "#if WRC_DEV_CHECKS\n"
    "#define push_ret_if_dev(c, r) ::wrc::push_ret(c, r)\n"
    "#else\n"
    "#define push_ret_if_dev(c, r) ((void)0)\n"
    "#endif\n"
    "[[noreturn]] void invalid_target(CPU& c);\n";
}  // namespace

bool generate(const Analysis& an, const CodegenConfig& cfg, CodegenStats* st, std::string* err) {
  namespace fs = std::filesystem;
  fs::create_directories(cfg.out_dir);
  // Declarations.
  {
    std::string h = "// Generated by wrc_recomp. Do not edit, do not commit.\n#pragma once\n#include \"cpu/guest.h\"\nnamespace wrc {\n";
    for (auto& [a, f] : an.funcs) {
      h += fmt("void %s(WRC_CPU_PARAM);\n", fn_name(a).c_str());
      if (cfg.wrap.count(a) && cfg.hle.count(a)) h += fmt("void %s_orig(WRC_CPU_PARAM);\n", fn_name(a).c_str());
    }
    h += "namespace hle {\n";
    std::set<std::string> names;
    for (auto& [a, n] : cfg.hle)
      if (names.insert(n).second) h += fmt("%s %s(CPU& c);\n", cfg.wrap.count(a) ? "bool" : "void", n.c_str());
    h += "}  // namespace hle\n}  // namespace wrc\n";
    write_if_changed(cfg.out_dir + "/funcs.h", h);
  }
  // Bodies, split into chunks of roughly equal instruction count.
  size_t total = 0;
  for (auto& [a, f] : an.funcs) total += (f.body_end - f.start) / 4;
  int nchunks = std::max(1, std::min(cfg.chunks, int(an.funcs.size() / 256) + 1));
  size_t per = total / size_t(nchunks) + 1, acc = 0;
  int chunk = 0;
  std::string out = kPrelude;
  auto flush = [&]() {
    out += "}  // namespace wrc\n";
    write_if_changed(cfg.out_dir + fmt("/code_%02d.cpp", chunk), out);
    out = kPrelude;
    ++chunk;
    acc = 0;
  };
  for (auto& [a, f] : an.funcs) {
    ++st->functions;
    auto h = cfg.hle.find(a);
    if (h != cfg.hle.end() && cfg.wrap.count(a)) {  // hook first, then the original unless handled
      ++st->hle;
      FuncEmitter(an, f, out, *st, cfg.poll_backedges, fn_name(a) + "_orig").emit();
      out += fmt("void %s(WRC_CPU_PARAM) {\n  c.pc = 0x%08Xu;\n  if (hle::%s(c)) WRC_RET(c, 0x%08Xu);\n  %s_orig(c);\n}\n\n",
                 fn_name(a).c_str(), a, h->second.c_str(), a, fn_name(a).c_str());
    } else if (h != cfg.hle.end()) {
      ++st->hle;
      out += fmt("void %s(WRC_CPU_PARAM) { c.pc = 0x%08Xu; hle::%s(c); WRC_RET(c, 0x%08Xu); }\n\n", fn_name(a).c_str(), a,
                 h->second.c_str(), a);
    } else {
      FuncEmitter(an, f, out, *st, cfg.poll_backedges).emit();
    }
    acc += (f.body_end - f.start) / 4;
    if (acc >= per && chunk < nchunks - 1) flush();
  }
  flush();
  // Dispatch table, sorted by address.
  {
    std::string d = "// Generated by wrc_recomp. Do not edit, do not commit.\n#include \"cpu/guest.h\"\n#include \"funcs.h\"\nnamespace wrc {\n";
    d += "struct DispatchEntry { uint32_t addr; GuestFn fn; };\n";
    d += fmt("extern const uint32_t g_dispatch_count = %zu;\n", an.funcs.size());
    d += "extern const DispatchEntry g_dispatch[] = {\n";
    for (auto& [a, f] : an.funcs) d += fmt("  {0x%08Xu, &%s},\n", a, fn_name(a).c_str());
    d += "};\n}  // namespace wrc\n";
    write_if_changed(cfg.out_dir + "/dispatch.cpp", d);
  }
  // Title symbols for the runtime (wrc::sym::<name>, see runtime/os/title_symbols.h).
  {
    std::string d = "// Generated by wrc_recomp from the title config. Do not edit, do not commit.\n#include <cstdint>\n";
    d += "namespace wrc::sym {\n";
    for (auto& [n, a] : cfg.symbols) d += fmt("extern const uint32_t %s = 0x%08Xu;\n", n.c_str(), a);
    d += "}  // namespace wrc::sym\n";
    write_if_changed(cfg.out_dir + "/title_symbols.cpp", d);
  }
  (void)err;
  return true;
}

}  // namespace wrc
