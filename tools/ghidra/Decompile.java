// Decompile functions to text. Args: <out file> <name-or-0xaddr> [...]
// Names are resolved with the program's symbol table (dtk names imported by ImportDtkSymbols).
// Output (game code) goes to gamedata/, which is git-ignored.
//@category Recomp
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.Symbol;

import java.io.PrintWriter;

public class Decompile extends GhidraScript {
  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    DecompInterface di = new DecompInterface();
    di.openProgram(currentProgram);
    try (PrintWriter out = new PrintWriter(args[0], "UTF-8")) {
      for (int i = 1; i < args.length; ++i) {
        if (args[i].startsWith("range:")) {  // range:0xSTART-0xEND: every function in it
          String[] p = args[i].substring(6).split("-");
          Address lo = toAddr(Long.parseLong(p[0].substring(2), 16));
          Address hi = toAddr(Long.parseLong(p[1].substring(2), 16));
          for (Function g : currentProgram.getFunctionManager().getFunctions(lo, true)) {
            if (g.getEntryPoint().compareTo(hi) >= 0) break;
            DecompileResults r = di.decompileFunction(g, 120, monitor);
            out.println("// ===== " + g.getName() + " @ " + g.getEntryPoint() + " size " + g.getBody().getNumAddresses());
            out.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// decompile failed: " + r.getErrorMessage());
          }
          continue;
        }
        Function f = null;
        if (args[i].startsWith("0x")) {
          Address a = toAddr(Long.parseLong(args[i].substring(2), 16));
          f = getFunctionContaining(a);
        } else {
          for (Symbol s : currentProgram.getSymbolTable().getSymbols(args[i])) {
            f = getFunctionAt(s.getAddress());
            if (f != null) break;
          }
        }
        if (f == null) {
          out.println("// " + args[i] + ": not found\n");
          continue;
        }
        DecompileResults r = di.decompileFunction(f, 120, monitor);
        out.println("// ===== " + f.getName() + " @ " + f.getEntryPoint() + " size " + f.getBody().getNumAddresses());
        out.println(r.decompileCompleted() ? r.getDecompiledFunction().getC() : "// decompile failed: " + r.getErrorMessage());
      }
    }
  }
}
