#include "analysis.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace wrc {
using ppc::Insn;
using ppc::Op;

std::string src_string(uint32_t s) {
  static const char* names[] = {"entry", "extab", "call", "ctor", "tail", "dataptr", "codeptr", "gap", "config"};
  std::string out;
  for (int i = 0; i < 9; ++i)
    if (s & (1u << i)) {
      if (!out.empty()) out += '+';
      out += names[i];
    }
  return out.empty() ? "-" : out;
}

bool AnalysisConfig::load(const std::string& path, std::string* err) {
  std::ifstream in(path);
  if (!in) {
    *err = "cannot open " + path;
    return false;
  }
  std::string line;
  int n = 0;
  while (std::getline(in, line)) {
    ++n;
    auto hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    std::istringstream ss(line);
    std::string kind, a, b, name;
    if (!(ss >> kind)) continue;
    ss >> a;
    auto num = [](const std::string& s) { return uint32_t(std::strtoul(s.c_str(), nullptr, 0)); };
    if (kind == "data") {
      ss >> b >> name;
      data.push_back({num(a), num(b), name});
    } else if (kind == "function") {
      functions.push_back(num(a));
    } else if (kind == "notfunction") {
      not_functions.insert(num(a));
    } else {
      *err = path + ":" + std::to_string(n) + ": unknown entry '" + kind + "'";
      return false;
    }
  }
  return true;
}

bool Analysis::is_code(uint32_t a) const {
  if (a & 3) return false;
  const DolSection* s = dol->section_at(a);
  return s && s->text;
}

uint32_t Analysis::word(uint32_t a) const {
  const DolSection* s = dol->section_at(a);
  return s ? s->word(a) : 0;
}

const Function* Analysis::func_containing(uint32_t a) const {
  auto it = funcs.upper_bound(a);
  if (it == funcs.begin()) return nullptr;
  --it;
  return a < it->second.end ? &it->second : nullptr;
}

namespace {
bool is_bctr(const Insn& in) { return in.op == Op::bcctr && in.rD() == 20 && !in.lk(); }
bool is_terminator(const Insn& in) {
  if (in.op == Op::b && !in.lk()) return true;
  if ((in.op == Op::bclr || in.op == Op::bcctr) && in.rD() == 20 && !in.lk()) return true;
  if (in.op == Op::rfi) return true;
  if (in.op == Op::tw && in.rD() == 31) return true;  // unconditional trap
  return false;
}
uint32_t branch_target(const Insn& in, uint32_t pc) {
  if (in.op == Op::b) return in.aa() ? uint32_t(in.li()) : pc + in.li();
  return in.aa() ? uint32_t(in.bd()) : pc + in.bd();
}
// GPR written by an instruction (only the forms the pattern matchers need), -1 if none tracked.
int gpr_written(const Insn& in) {
  switch (in.op) {
    case Op::addi: case Op::addis: case Op::lwz: case Op::lwzx: case Op::lwzu: case Op::lwzux:
    case Op::add: case Op::mfspr: case Op::lbz: case Op::lhz: case Op::subf: case Op::mulli:
    case Op::addic: case Op::lha: case Op::lbzx: case Op::lhzx: case Op::mullw: case Op::neg:
      return int(in.rD());
    case Op::rlwinm: case Op::ori: case Op::oris: case Op::or_: case Op::and_: case Op::andi_:
    case Op::xori: case Op::slw: case Op::srw: case Op::srawi: case Op::extsb: case Op::extsh:
    case Op::rlwimi: case Op::xor_: case Op::andc: case Op::nor:
      return int(in.rA());  // logical / rotate forms write rA
    default: return -1;
  }
}
// Stack-frame prologues: stwu r1,-N(r1), or the aligned-stack form rlwinm r11,r1,0,27|28,31.
bool is_prologue(const Insn& in) {
  if (in.op == Op::stwu && in.rD() == 1 && in.rA() == 1 && in.simm() < 0) return true;
  if (in.op == Op::rlwinm && in.rA() == 11 && in.rD() == 1 && in.rB() == 0 && in.me() == 31 &&
      (in.rC() == 27 || in.rC() == 28))
    return true;
  return false;
}

class Discover {
 public:
  Discover(const Dol& dol, const AnalysisConfig& cfg) : cfg_(cfg) { a_.dol = &dol; }

  Analysis run() {
    const Dol& dol = *a_.dol;
    for (auto& d : cfg_.data) a_.data_bytes += d.end - d.start;
    add(dol.entry, kSrcEntry);
    for (uint32_t s : cfg_.functions) add(s, kSrcConfig);
    read_extab();
    read_ctor_table(0x8052E360);  // .ctors (data2), zero-terminated
    read_ctor_table(0x8052E680);  // .dtors (data3)
    scan_calls();
    find_jump_tables();
    // Phase A: strong seeds only, to a fixed point; records every reachable instruction.
    fixpoint();
    // Phase B: pointer seeds, rejected when they land on code another function already reaches
    // (coincidental data values, addresses of patch slots inside code templates).
    weak_phase_ = true;
    scan_data_pointers();
    scan_code_pointers();
    fixpoint();
    check_bodies();
    return std::move(a_);
  }

 private:
  const AnalysisConfig& cfg_;
  Analysis a_;
  std::map<uint32_t, uint32_t> starts_;      // start -> src flags
  std::map<uint32_t, uint32_t> extab_size_;  // start -> size
  std::set<uint32_t> table_words_;           // addresses of jump-table entries (not data pointers)
  std::map<uint32_t, const JumpTable*> table_at_bctr_;
  std::set<uint32_t> reachable_;  // instructions reached by some function's flow (last pass)
  bool weak_phase_ = false;

  void fixpoint() {
    for (int pass = 0; pass < 64; ++pass) {
      build_extents();
      size_t before = starts_.size();
      flow_all();
      if (starts_.size() == before) break;
    }
    build_extents();
  }

  bool code_ok(uint32_t s) const { return a_.valid_code(s) && !cfg_.is_data(s); }
  void add(uint32_t s, uint32_t src) {
    if (!code_ok(s)) return;
    // Config rejections hold for every inferred source; only calls and config itself override.
    if (cfg_.not_functions.count(s) && !(src & (kSrcConfig | kSrcCall))) return;
    starts_[s] |= src;
  }
  // Weak seeds (pointers) must look like a function start: after a terminator or padding, or
  // a frame prologue themselves. Jump-table labels and config rejections are never starts.
  void add_weak(uint32_t s, uint32_t src) {
    if (!code_ok(s) || a_.labels.count(s) || cfg_.not_functions.count(s) || inside_extab_function(s)) return;
    if (starts_.count(s)) {
      starts_[s] |= src;
      return;
    }
    if (reachable_.count(s)) {
      a_.rejected_weak.push_back(s);
      return;
    }
    Insn prev = a_.insn(s - 4);
    bool after_end = !a_.is_code(s - 4) || a_.word(s - 4) == 0 || is_terminator(prev) || cfg_.is_data(s - 4);
    if (after_end || is_prologue(a_.insn(s))) {
      starts_[s] |= src;
    } else {
      a_.rejected_weak.push_back(s);
    }
  }

  uint32_t rd(uint32_t a) const { return a_.word(a); }
  bool in_data(uint32_t a) const {
    const DolSection* s = a_.dol->section_at(a);
    return s && !s->text;
  }

  void read_extab() {
    // extabindex (DOL data1): entries {function, size, extab entry}, then _eti_init_info
    // {eti start, eti end, code start, code size}.
    const DolSection* idx = nullptr;
    for (auto& s : a_.dol->sections)
      if (s.index == 8) idx = &s;
    if (!idx) return;
    for (uint32_t p = idx->addr; p + 12 <= idx->addr + idx->size; p += 12) {
      uint32_t fn = idx->word(p), size = idx->word(p + 4), ex = idx->word(p + 8);
      if (fn == idx->addr) {
        a_.eti_code_start = ex;
        if (p + 16 <= idx->addr + idx->size) a_.eti_code_size = idx->word(p + 12);
        break;
      }
      if (!a_.is_code(fn) || size == 0 || !in_data(ex)) break;
      add(fn, kSrcExtab);
      extab_size_[fn] = size;
    }
  }

  void read_ctor_table(uint32_t at) {
    const DolSection* s = a_.dol->section_at(at);
    if (!s || s->text) return;
    for (uint32_t p = at; p < s->addr + s->size; p += 4) {
      uint32_t v = s->word(p);
      if (!v) break;
      add(v, kSrcCtor);
    }
  }

  template <class F>
  void for_each_code(F f) {
    for (auto& s : a_.dol->sections) {
      if (!s.text) continue;
      for (uint32_t pc = s.addr; pc < s.addr + s.size; pc += 4)
        if (!cfg_.is_data(pc)) f(pc, ppc::decode(s.word(pc)), s);
    }
  }

  void scan_calls() {
    for_each_code([&](uint32_t pc, const Insn& in, const DolSection&) {
      if ((in.op == Op::b || in.op == Op::bc) && in.lk()) add(branch_target(in, pc), kSrcCall);
    });
  }

  // CodeWarrior switch: cmplwi crN,rIdx,K ; bgt default ; lis rH,tbl@ha ; rlwinm rI,rIdx,2,0,29 ;
  // addi rT,rH,tbl@l ; lwzx rZ,rT,rI ; mtctr rZ ; bctr   (order varies with scheduling)
  void find_jump_tables() {
    for_each_code([&](uint32_t pc, const Insn& in, const DolSection&) {
      if (!is_bctr(in)) return;
      JumpTable jt;
      if (match_table(pc, &jt)) {
        for (uint32_t i = 0; i < jt.count; ++i) {
          uint32_t t = rd(jt.table + 4 * i);
          jt.targets.push_back(t);
          a_.labels.insert(t);
          table_words_.insert(jt.table + 4 * i);
        }
        a_.tables.push_back(std::move(jt));
      } else {
        a_.unresolved_bctr.push_back(pc);
      }
    });
    for (auto& t : a_.tables) table_at_bctr_[t.bctr] = &t;
  }

  bool find_def(uint32_t pc, int reg, int limit, uint32_t* at, Insn* out) const {
    for (int k = 1; k <= limit; ++k) {
      uint32_t p = pc - 4 * k;
      if (!a_.is_code(p)) return false;
      Insn in = a_.insn(p);
      if (is_terminator(in)) return false;
      if (gpr_written(in) == reg) {
        *at = p;
        *out = in;
        return true;
      }
    }
    return false;
  }

  // A table base kept in a callee-saved register is often loaded once near the function start
  // (lis hoisted out of the switch). Search back to the closest frame prologue for "lis reg,hi";
  // any other write to reg in between rejects the match (the table entries are validated after).
  bool find_hoisted_lis(uint32_t from, int reg, Insn* out) const {
    for (int k = 1; k <= 4096; ++k) {
      uint32_t p = from - 4 * k;
      if (!a_.is_code(p) || cfg_.is_data(p)) return false;
      Insn in = a_.insn(p);
      if (in.op == Op::addis && in.rA() == 0 && int(in.rD()) == reg) {
        *out = in;
        return true;
      }
      if (gpr_written(in) == reg) return false;
      if (is_prologue(in)) return false;
    }
    return false;
  }

  bool match_table(uint32_t bctr, JumpTable* jt) {
    int rz = -1;
    uint32_t p = bctr;
    for (int k = 1; k <= 8; ++k) {
      Insn in = a_.insn(bctr - 4 * k);
      if (in.op == Op::mtspr && in.spr() == 9) {
        rz = int(in.rD());
        p = bctr - 4 * k;
        break;
      }
      if (is_terminator(in)) return false;
    }
    if (rz < 0) return false;
    uint32_t at;
    Insn ld;
    if (!find_def(p, rz, 16, &at, &ld) || ld.op != Op::lwzx) return false;
    for (int side = 0; side < 2; ++side) {
      int base = int(side == 0 ? ld.rA() : ld.rB());
      int index = int(side == 0 ? ld.rB() : ld.rA());
      uint32_t at2;
      Insn lo;
      if (!find_def(at, base, 24, &at2, &lo)) continue;
      if (lo.op != Op::addi || lo.rA() == 0) continue;
      uint32_t at3;
      Insn hi;
      bool found_hi = find_def(at2, int(lo.rA()), 24, &at3, &hi) && hi.op == Op::addis && hi.rA() == 0;
      if (!found_hi) found_hi = find_hoisted_lis(at2, int(lo.rA()), &hi);
      if (!found_hi) continue;
      uint32_t table = (hi.uimm() << 16) + uint32_t(lo.simm());
      if (!in_data(table) || (table & 3)) continue;
      jt->bctr = bctr;
      jt->table = table;
      uint32_t at4;
      Insn sl;
      if (find_def(at, index, 32, &at4, &sl) && sl.op == Op::rlwinm && sl.rB() == 2 && sl.rC() == 0 &&
          sl.me() == 29) {
        int ridx = int(sl.rD());
        for (int k = 1; k <= 40; ++k) {
          uint32_t q = at4 - 4 * k;
          if (!a_.is_code(q)) break;
          Insn c = a_.insn(q);
          if (c.op == Op::cmpli && int(c.rA()) == ridx) {
            jt->count = c.uimm() + 1;
            jt->bounded = true;
            break;
          }
          if (is_terminator(c) || gpr_written(c) == ridx) break;
        }
      }
      if (!jt->bounded) {
        uint32_t n = 0;
        while (n < 1024) {
          uint32_t t = rd(table + 4 * n);
          if (!in_data(table + 4 * n) || !code_ok(t) || t + 0x20000 < bctr || t > bctr + 0x20000) break;
          ++n;
        }
        jt->count = n;
      }
      for (uint32_t i = 0; i < jt->count; ++i) {  // every entry must be code near the bctr
        uint32_t t = rd(table + 4 * i);
        if (!in_data(table + 4 * i) || !code_ok(t) || t + 0x20000 < bctr || t > bctr + 0x20000) return false;
      }
      return jt->count > 0;
    }
    return false;
  }

  void scan_data_pointers() {
    for (auto& s : a_.dol->sections) {
      if (s.text) continue;
      for (uint32_t p = s.addr; p + 4 <= s.addr + s.size; p += 4) {
        if (table_words_.count(p)) continue;
        add_weak(s.word(p), kSrcDataPtr);
      }
    }
  }

  void scan_code_pointers() {
    for_each_code([&](uint32_t pc, const Insn& hi, const DolSection& s) {
      if (hi.op != Op::addis || hi.rA() != 0) return;
      for (int k = 1; k <= 12; ++k) {
        uint32_t q = pc + 4 * k;
        if (!s.contains(q)) break;
        Insn lo = ppc::decode(s.word(q));
        uint32_t v = 0;
        if (lo.op == Op::addi && lo.rA() == hi.rD()) v = (hi.uimm() << 16) + uint32_t(lo.simm());
        else if (lo.op == Op::ori && lo.rD() == hi.rD()) v = (hi.uimm() << 16) | lo.uimm();
        if (v) {
          add_weak(v, kSrcCodePtr);
          break;
        }
        if (is_terminator(lo) || gpr_written(lo) == int(hi.rD())) break;
      }
    });
  }

  bool inside_extab_function(uint32_t v) const {
    auto it = extab_size_.upper_bound(v);
    if (it == extab_size_.begin()) return false;
    --it;
    return v > it->first && v < it->first + it->second;
  }

  void build_extents() {
    a_.funcs.clear();
    for (auto it = starts_.begin(); it != starts_.end(); ++it) {
      Function f;
      f.start = it->first;
      f.src = it->second;
      const DolSection* s = a_.dol->section_at(f.start);
      auto next = std::next(it);
      uint32_t lim = s->addr + s->size;
      for (auto& d : cfg_.data)  // a data range ends the function
        if (d.start > f.start && d.start < lim) lim = d.start;
      f.end = (next != starts_.end() && next->first < lim) ? next->first : lim;
      auto ex = extab_size_.find(f.start);
      if (ex != extab_size_.end()) f.extab_size = ex->second;
      uint32_t be = f.end;
      while (be > f.start && rd(be - 4) == 0) be -= 4;
      f.body_end = be;
      a_.funcs[f.start] = f;
    }
  }

  // Control flow inside each function's extent. Branches leaving the extent are tail calls;
  // b into a frame prologue is a tail call even inside the extent; code after the last
  // reachable instruction (past padding) is another function.
  // A real function start follows a terminator or padding (CodeWarrior lays functions out back
  // to back), or is a frame prologue itself.
  bool looks_like_start(uint32_t s) const {
    if (!a_.is_code(s - 4) || a_.word(s - 4) == 0 || cfg_.is_data(s - 4)) return true;
    return is_terminator(a_.insn(s - 4)) || is_prologue(a_.insn(s));
  }

  void flow_all() {
    std::vector<uint32_t> new_tail;
    std::set<uint32_t> new_gap;
    reachable_.clear();
    a_.gap_after_bctr.clear();
    for (auto& [st, f] : a_.funcs) {
      // Follow flow from the start; code after the last reachable instruction is the next
      // function, followed at once within the same extent (runs of pointer-only functions).
      uint32_t cur = f.start;
      while (cur < f.end) {
        uint32_t max_pc = flow_one(cur, f.end, &new_tail);
        uint32_t p = max_pc + 4;
        while (p < f.end && rd(p) == 0) p += 4;
        if (p >= f.end) break;
        // CodeWarrior emits a dead "blr" after a function's final tail branch (b / bctr). An
        // unreferenced lone blr right after the last reachable terminator belongs to that function.
        if (p == max_pc + 4 && is_terminator(a_.insn(max_pc)) && a_.word(p) == 0x4E800020 && !starts_.count(p)) {
          // Not marked reachable: a vtable pointer to it (empty virtual method) still makes it a
          // function in the pointer phase.
          p += 4;
          while (p < f.end && rd(p) == 0) p += 4;
          if (p >= f.end) break;
        }
        if (!starts_.count(p)) {
          new_gap.insert(p);
          Insn last = a_.insn(max_pc);
          if (is_bctr(last) && !table_at_bctr_.count(max_pc)) a_.gap_after_bctr.push_back(p);
        }
        cur = p;
      }
    }
    for (uint32_t t : new_tail) {
      if (looks_like_start(t)) add(t, kSrcTail);
      else a_.rejected_tail.insert(t);
    }
    for (uint32_t g : new_gap) add(g, kSrcGap);
  }

  // Flow from `start` inside [start, end); returns the highest reached instruction address.
  uint32_t flow_one(uint32_t start, uint32_t end, std::vector<uint32_t>* new_tail) {
    std::vector<uint32_t> work{start};
    std::set<uint32_t> seen;
    uint32_t max_pc = start;
    while (!work.empty()) {
      uint32_t pc = work.back();
      work.pop_back();
      while (pc >= start && pc < end && seen.insert(pc).second) {
        max_pc = std::max(max_pc, pc);
        reachable_.insert(pc);
        Insn in = a_.insn(pc);
        if (in.op == Op::Invalid) break;
        if ((in.op == Op::b || in.op == Op::bc) && !in.lk()) {
          uint32_t t = branch_target(in, pc);
          if (t < start || t >= end) {
            if (in.op == Op::b && !starts_.count(t)) new_tail->push_back(t);
          } else if (in.op == Op::b && t != start && is_prologue(a_.insn(t)) && !starts_.count(t)) {
            new_tail->push_back(t);
          } else if (starts_.count(t) && t != start) {
            // branch to another known start inside this extent: a tail call, not internal flow
          } else {
            work.push_back(t);
          }
          if (in.op == Op::b) break;
        } else if (is_bctr(in)) {
          auto jt = table_at_bctr_.find(pc);
          if (jt != table_at_bctr_.end())
            for (uint32_t t : jt->second->targets) work.push_back(t);
          break;
        } else if (is_terminator(in)) {
          break;
        }
        pc += 4;
      }
    }
    return max_pc;
  }

  void check_bodies() {
    for (auto& [st, f] : a_.funcs) {
      bool bad = false;
      for (uint32_t pc = f.start; pc < f.body_end; pc += 4) {
        Insn in = a_.insn(pc);
        if (in.op == Op::Invalid && !bad) {
          a_.invalid_in_body.push_back(pc);
          bad = true;
        }
        if ((in.op == Op::bc || in.op == Op::b) && !in.lk()) {
          uint32_t t = branch_target(in, pc);
          if (t < f.start || t >= f.end) {
            const Function* g = a_.func_containing(t);
            if (!g || g->start != t) a_.branch_into_body.push_back(pc);
          }
        }
      }
      if (f.body_end > f.start && !is_terminator(a_.insn(f.body_end - 4))) a_.fallthrough.push_back(f.start);
    }
  }
};
}  // namespace

Analysis analyze(const Dol& dol, const AnalysisConfig& cfg) { return Discover(dol, cfg).run(); }

}  // namespace wrc
