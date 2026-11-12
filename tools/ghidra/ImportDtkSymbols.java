// Seed a Ghidra program with dtk's symbols.txt: functions (with size) and named data labels.
// Usage (headless): -preScript ImportDtkSymbols.java <path to symbols.txt>
// dtk symbols.txt line: name = .section:0xADDR; // type:function size:0x1C scope:global ...
//@category Recomp
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.symbol.SourceType;

import java.nio.file.Files;
import java.nio.file.Path;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

public class ImportDtkSymbols extends GhidraScript {
  private static final Pattern LINE = Pattern.compile(
      "^(\\S+) = \\.?([\\w.]+):0x([0-9A-Fa-f]+); // type:(\\w+)(?: size:0x([0-9A-Fa-f]+))?.*$");

  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    if (args.length < 1) throw new IllegalArgumentException("need path to symbols.txt");
    int fns = 0, labels = 0, failed = 0;
    for (String line : Files.readAllLines(Path.of(args[0]))) {
      Matcher m = LINE.matcher(line.trim());
      if (!m.matches()) continue;
      String name = m.group(1);
      Address a = toAddr(Long.parseLong(m.group(3), 16));
      boolean generic = name.matches("^(fn|lbl|func)_[0-9A-Fa-f]+$");
      try {
        if (m.group(4).equals("function")) {
          disassemble(a);
          Function f = getFunctionAt(a);
          if (f == null) f = createFunction(a, generic ? null : name);
          if (f == null) { failed++; continue; }
          if (!generic) f.setName(name, SourceType.IMPORTED);
          fns++;
        } else if (!generic) {
          createLabel(a, name, true, SourceType.IMPORTED);
          labels++;
        }
      } catch (Exception e) {
        failed++;
      }
    }
    println(String.format("ImportDtkSymbols: functions=%d labels=%d failed=%d", fns, labels, failed));
  }
}
