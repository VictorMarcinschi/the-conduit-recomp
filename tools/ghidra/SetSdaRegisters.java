// Set the CodeWarrior small-data anchors (r2, r13) as constant register values over every
// executable block, so Ghidra creates references for r2/r13-relative loads and stores.
// Usage (headless): -preScript SetSdaRegisters.java <r2 hex> <r13 hex>
//@category Recomp
import ghidra.app.script.GhidraScript;
import ghidra.program.model.lang.Register;
import ghidra.program.model.listing.ProgramContext;
import ghidra.program.model.mem.MemoryBlock;

import java.math.BigInteger;

public class SetSdaRegisters extends GhidraScript {
  @Override
  protected void run() throws Exception {
    String[] args = getScriptArgs();
    BigInteger r2 = new BigInteger(args[0].replace("0x", ""), 16);
    BigInteger r13 = new BigInteger(args[1].replace("0x", ""), 16);
    ProgramContext ctx = currentProgram.getProgramContext();
    Register reg2 = currentProgram.getRegister("r2");
    Register reg13 = currentProgram.getRegister("r13");
    int blocks = 0;
    for (MemoryBlock b : currentProgram.getMemory().getBlocks()) {
      if (!b.isExecute()) continue;
      ctx.setValue(reg2, b.getStart(), b.getEnd(), r2);
      ctx.setValue(reg13, b.getStart(), b.getEnd(), r13);
      blocks++;
    }
    println(String.format("SetSdaRegisters: r2=0x%X r13=0x%X on %d executable blocks", r2, r13, blocks));
  }
}
