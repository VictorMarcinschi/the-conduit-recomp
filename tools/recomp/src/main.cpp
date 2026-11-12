// wrc_recomp: Broadway (PowerPC 750CL + paired singles) -> C++ static recompiler.
//   wrc_recomp disasm <main.dol> <out.txt>   every .text word in objdump -M broadway,raw syntax
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <map>

#include "analysis.h"
#include "codegen.h"
#include "dol.h"
#include "ppc.h"

namespace {
int cmd_disasm(const char* dol_path, const char* out_path) {
  wrc::Dol dol;
  std::string err;
  if (!dol.load(dol_path, &err)) {
    std::fprintf(stderr, "wrc_recomp: %s\n", err.c_str());
    return 1;
  }
  FILE* out = std::fopen(out_path, "w");
  if (!out) {
    std::fprintf(stderr, "wrc_recomp: cannot write %s\n", out_path);
    return 1;
  }
  size_t words = 0, invalid = 0;
  for (const auto& s : dol.sections) {
    if (!s.text) continue;
    for (uint32_t a = s.addr; a < s.addr + s.size; a += 4) {
      auto in = wrc::ppc::decode(s.word(a));
      if (in.op == wrc::ppc::Op::Invalid) ++invalid;
      std::fprintf(out, "%08x:\t%s\n", a, wrc::ppc::disasm(in, a).c_str());
      ++words;
    }
  }
  std::fclose(out);
  std::fprintf(stderr, "wrc_recomp disasm: %zu words, %zu invalid\n", words, invalid);
  return 0;
}
}  // namespace

int cmd_functions(const char* dol_path, const char* out_path, const char* cfg_path) {
  wrc::Dol dol;
  std::string err;
  if (!dol.load(dol_path, &err)) {
    std::fprintf(stderr, "wrc_recomp: %s\n", err.c_str());
    return 1;
  }
  wrc::AnalysisConfig cfg;
  if (cfg_path && !cfg.load(cfg_path, &err)) {
    std::fprintf(stderr, "wrc_recomp: %s\n", err.c_str());
    return 1;
  }
  wrc::Analysis an = wrc::analyze(dol, cfg);
  FILE* out = std::fopen(out_path, "w");
  if (!out) return 1;
  std::map<uint32_t, size_t> by_src;
  uint64_t covered = 0, text = 0;
  for (auto& s : dol.sections)
    if (s.text) text += s.size;
  for (auto& [st, f] : an.funcs) {
    std::fprintf(out, "func %08x %08x %08x %s\n", f.start, f.end, f.body_end, wrc::src_string(f.src).c_str());
    covered += f.end - f.start;
    for (int i = 0; i < 9; ++i)
      if (f.src & (1u << i)) by_src[1u << i]++;
  }
  size_t bounded = 0, entries = 0;
  for (auto& t : an.tables) {
    bounded += t.bounded;
    entries += t.count;
    std::fprintf(out, "jumptable %08x table %08x count %u %s\n", t.bctr, t.table, t.count, t.bounded ? "bounded" : "scanned");
  }
  for (uint32_t a : an.unresolved_bctr) std::fprintf(out, "unresolved_bctr %08x\n", a);
  for (uint32_t a : an.fallthrough) std::fprintf(out, "fallthrough %08x\n", a);
  for (uint32_t a : an.invalid_in_body) std::fprintf(out, "invalid_in_body %08x\n", a);
  for (uint32_t a : an.branch_into_body) std::fprintf(out, "branch_into_body %08x\n", a);
  for (uint32_t a : an.gap_after_bctr) std::fprintf(out, "gap_after_bctr %08x\n", a);
  for (uint32_t a : an.rejected_weak) std::fprintf(out, "rejected_weak %08x\n", a);
  for (auto& d : cfg.data) std::fprintf(out, "data %08x %08x %s\n", d.start, d.end, d.name.c_str());
  std::fclose(out);
  std::fprintf(stderr, "functions %zu  text covered 0x%llx / 0x%llx (from first start)\n", an.funcs.size(),
               (unsigned long long)covered, (unsigned long long)text);
  std::fprintf(stderr, "eti code 0x%08x size 0x%x\n", an.eti_code_start, an.eti_code_size);
  for (auto& [bit, n] : by_src) std::fprintf(stderr, "  src %-8s %zu\n", wrc::src_string(bit).c_str(), n);
  std::fprintf(stderr, "jump tables %zu (%zu bounded, %zu entries, %zu labels)  unresolved bctr %zu\n",
               an.tables.size(), bounded, entries, an.labels.size(), an.unresolved_bctr.size());
  std::fprintf(stderr,
               "fallthrough %zu  invalid_in_body %zu  branch_into_body %zu  gap_after_bctr %zu  rejected_weak %zu  "
               "rejected_tail %zu  data bytes 0x%x\n",
               an.fallthrough.size(), an.invalid_in_body.size(), an.branch_into_body.size(), an.gap_after_bctr.size(),
               an.rejected_weak.size(), an.rejected_tail.size(), an.data_bytes);
  return 0;
}

int cmd_generate(const char* dol_path, const char* cfg_path, const char* hle_path, const char* out_dir,
                 uint32_t raw_addr = 0) {
  wrc::Dol dol;
  std::string err;
  if (raw_addr ? !dol.load_raw(dol_path, raw_addr, &err) : !dol.load(dol_path, &err)) {
    std::fprintf(stderr, "wrc_recomp: %s\n", err.c_str());
    return 1;
  }
  wrc::AnalysisConfig acfg;
  if (!acfg.load(cfg_path, &err)) {
    std::fprintf(stderr, "wrc_recomp: %s\n", err.c_str());
    return 1;
  }
  wrc::CodegenConfig gcfg;
  gcfg.out_dir = out_dir;
  if (!gcfg.load_hle(hle_path, &err)) {
    std::fprintf(stderr, "wrc_recomp: %s\n", err.c_str());
    return 1;
  }
  {  // symbols.txt beside hle.txt (title addresses for the runtime), optional
    std::string sym = hle_path;
    auto slash = sym.find_last_of("/\\");
    sym = (slash == std::string::npos ? std::string() : sym.substr(0, slash + 1)) + "symbols.txt";
    if (FILE* f = std::fopen(sym.c_str(), "r")) {
      std::fclose(f);
      if (!gcfg.load_symbols(sym, &err)) {
        std::fprintf(stderr, "wrc_recomp: %s\n", err.c_str());
        return 1;
      }
    }
  }
  wrc::Analysis an = wrc::analyze(dol, acfg);
  if (!an.invalid_in_body.empty() || !an.branch_into_body.empty()) {
    std::fprintf(stderr, "wrc_recomp: analysis not clean (invalid_in_body %zu, branch_into_body %zu)\n",
                 an.invalid_in_body.size(), an.branch_into_body.size());
    return 1;
  }
  wrc::CodegenStats st;
  if (!wrc::generate(an, gcfg, &st, &err)) {
    std::fprintf(stderr, "wrc_recomp: %s\n", err.c_str());
    return 1;
  }
  std::fprintf(stderr,
               "generated %zu functions (%zu HLE), %zu instructions, %zu tail calls, %zu fall-throughs, "
               "%zu switch tables, %zu indirect jumps, %zu indirect calls -> %s\n",
               st.functions, st.hle, st.instructions, st.tail_calls, st.fallthroughs, st.switch_tables,
               st.indirect_jumps, st.indirect_calls, out_dir);
  return 0;
}

int main(int argc, char** argv) {
  if (argc >= 6 && std::strcmp(argv[1], "generate") == 0) return cmd_generate(argv[2], argv[3], argv[4], argv[5]);
  // Test programs: raw blob at an address, function starts from an analysis config file.
  if (argc >= 7 && std::strcmp(argv[1], "generate-blob") == 0)
    return cmd_generate(argv[2], argv[4], argv[5], argv[6], uint32_t(std::strtoul(argv[3], nullptr, 0)));
  if (argc >= 4 && std::strcmp(argv[1], "disasm") == 0) return cmd_disasm(argv[2], argv[3]);
  if (argc >= 4 && std::strcmp(argv[1], "functions") == 0)
    return cmd_functions(argv[2], argv[3], argc >= 5 ? argv[4] : nullptr);
  std::puts(
      "usage:\n"
      "  wrc_recomp disasm <main.dol> <out.txt>\n"
      "  wrc_recomp functions <main.dol> <out.txt> [analysis.txt]\n"
      "  wrc_recomp generate <main.dol> <analysis.txt> <hle.txt> <out dir>\n"
      "  wrc_recomp generate-blob <code.bin> <load addr> <analysis.txt> <hle.txt> <out dir>");
  return argc < 2 ? 1 : 0;
}
