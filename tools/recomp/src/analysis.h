// Static analysis of main.dol: function discovery and CodeWarrior jump tables.
#pragma once
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "dol.h"
#include "ppc.h"

namespace wrc {

enum FuncSrc : uint32_t {
  kSrcEntry = 1u << 0,     // DOL entry point
  kSrcExtab = 1u << 1,     // extabindex entry (exact start + size)
  kSrcCall = 1u << 2,      // target of bl / bcl
  kSrcCtor = 1u << 3,      // .ctors / .dtors table
  kSrcTail = 1u << 4,      // target of b / bc leaving the caller's extent
  kSrcDataPtr = 1u << 5,   // aligned code address stored in a data section (vtables, callbacks)
  kSrcCodePtr = 1u << 6,   // code address built with lis + addi/ori in code
  kSrcGap = 1u << 7,       // code after a known function end (extab size) before the next start
  kSrcConfig = 1u << 8,    // per-title config
};
std::string src_string(uint32_t src);

struct Function {
  uint32_t start = 0;
  uint32_t end = 0;       // exclusive, includes trailing padding up to the next function
  uint32_t body_end = 0;  // exclusive, last non-padding word + 4
  uint32_t src = 0;
  uint32_t extab_size = 0;  // from extabindex, 0 if none
};

struct JumpTable {
  uint32_t bctr = 0;   // address of the bctr
  uint32_t table = 0;  // address of the table in a data section
  uint32_t count = 0;  // entries
  bool bounded = false;  // count from a cmplwi bound (else from scanning valid entries)
  std::vector<uint32_t> targets;
};

struct Analysis {
  const Dol* dol = nullptr;
  std::map<uint32_t, Function> funcs;
  std::vector<JumpTable> tables;
  std::set<uint32_t> labels;               // jump-table targets (inside functions)
  std::vector<uint32_t> unresolved_bctr;   // bctr (no link) not recognised as a jump table
  std::vector<uint32_t> fallthrough;       // functions whose body does not end in a terminator
  std::vector<uint32_t> invalid_in_body;   // invalid words inside function bodies
  std::vector<uint32_t> branch_into_body;  // b/bc targets inside another function's body (not its start)
  std::vector<uint32_t> gap_after_bctr;    // gap starts right after an unresolved bctr (suspect)
  std::vector<uint32_t> rejected_weak;     // weak seeds rejected by the predecessor rule
  std::set<uint32_t> rejected_tail;        // b targets outside the caller that do not look like a start
  uint32_t data_bytes = 0;                 // bytes of text classified as data by config
  uint32_t eti_code_start = 0, eti_code_size = 0;

  bool is_code(uint32_t a) const;  // inside a text section, 4-aligned
  uint32_t word(uint32_t a) const;
  ppc::Insn insn(uint32_t a) const { return ppc::decode(word(a)); }
  bool valid_code(uint32_t a) const { return is_code(a) && insn(a).op != ppc::Op::Invalid; }
  const Function* func_containing(uint32_t a) const;
};

struct DataRange {
  uint32_t start, end;
  std::string name;
};

struct AnalysisConfig {
  std::vector<DataRange> data;        // data inside text sections
  std::vector<uint32_t> functions;    // forced starts
  std::set<uint32_t> not_functions;   // rejected weak starts
  bool load(const std::string& path, std::string* err);
  bool is_data(uint32_t a) const {
    for (auto& d : data)
      if (a >= d.start && a < d.end) return true;
    return false;
  }
};

// Runs discovery to a fixed point.
Analysis analyze(const Dol& dol, const AnalysisConfig& cfg);

}  // namespace wrc
