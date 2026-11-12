// For every "<< RVL_SDK - LIB ..." banner string: find the pointer(s) to it, the code that reads
// the pointer, and the function containing that code (normally LIBInit calling OSRegisterVersion).
// Prints "BANNER lib=<LIB> string=<addr> ptr=<addr> fn=<entry> name=<current name>".
// With script arg "rename", functions still carrying a generic name become <LIB>Init_guess.
//@category Recomp
import ghidra.app.script.GhidraScript;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Data;
import ghidra.program.model.listing.Function;
import ghidra.program.model.mem.MemoryBlock;
import ghidra.program.model.symbol.Reference;
import ghidra.program.model.symbol.SourceType;

import java.util.regex.Matcher;
import java.util.regex.Pattern;

public class SdkBannerInits extends GhidraScript {
  @Override
  protected void run() throws Exception {
    boolean rename = getScriptArgs().length > 0 && getScriptArgs()[0].equals("rename");
    Pattern p = Pattern.compile("<< RVL_SDK - (\\S+)");
    byte[] needle = "<< RVL_SDK - ".getBytes();
    for (MemoryBlock b : currentProgram.getMemory().getBlocks()) {
      if (!b.isInitialized()) continue;
      Address a = b.getStart();
      while (a != null && a.compareTo(b.getEnd()) < 0) {
        Address hit = currentProgram.getMemory().findBytes(a, b.getEnd(), needle, null, true, monitor);
        if (hit == null) break;
        byte[] buf = new byte[64];
        currentProgram.getMemory().getBytes(hit, buf);
        Matcher m = p.matcher(new String(buf, java.nio.charset.StandardCharsets.ISO_8859_1));
        String lib = m.find() ? m.group(1) : "?";
        // Banners usually start with a prefix byte or two; search refs to the hit and a few bytes before.
        boolean any = false;
        for (int back = 0; back <= 4 && !any; back++) {
          Address s = hit.subtract(back);
          for (Reference r : getReferencesTo(s)) {
            Address from = r.getFromAddress();
            Function f = getFunctionContaining(from);
            if (f != null) {
              report(lib, s, from, f, rename);
              any = true;
              continue;
            }
            // Data pointer: follow refs to the pointer.
            for (Reference r2 : getReferencesTo(from)) {
              Function f2 = getFunctionContaining(r2.getFromAddress());
              if (f2 != null) {
                report(lib, s, from, f2, rename);
                any = true;
              }
            }
          }
        }
        if (!any) println("BANNER lib=" + lib + " string=" + hit + " (no code reference found)");
        a = hit.add(needle.length);
      }
    }
  }

  private void report(String lib, Address str, Address ptr, Function f, boolean rename) throws Exception {
    String name = f.getName();
    if (rename && name.matches("^(FUN|fn|func)_[0-9A-Fa-f]+$")) {
      f.setName(lib + "Init_guess", SourceType.ANALYSIS);
    }
    println("BANNER lib=" + lib + " string=" + str + " ptr=" + ptr + " fn=" + f.getEntryPoint() + " name=" + name);
  }
}
