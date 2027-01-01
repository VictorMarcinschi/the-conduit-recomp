# Recompiler (`tools/recomp/`, `wrc_recomp`)

Broadway (PowerPC 750CL + paired singles) → C++ at build time. Phase 2 gates, each with its
measured result and the command that reproduces it.

## Gate 1: decoder = GNU objdump on the game's own code (passed 2026-11-10)

```bash
python -I tools/recomp/check_decoder.py gamedata/extracted/DATA/sys/main.dol "build/debug/wrc_recomp.exe" gamedata/analysis/disasm
```

- Reference: GNU binutils 2.47 `powerpc-eabi-objdump -D -z -M broadway,raw` (raw = no extended
  mnemonics, so each encoding has one spelling). Words it prints as `.long` are re-checked with
  `-M ppc32,750cl,any,raw`: Broadway mode does not print `mftb`, and `any` names `lmw` by its
  POWER name `lm`.
- Result: **1,349,040 of 1,349,040 `.text` words match, 0 mismatches.** 7,144 words are invalid
  in both (6,302 zero words of padding + 842 data words, e.g. MetroTRK's text inside `.init`);
  10 words came from the `any` reference (6 × `mftb`, 4 × `lmw r0,0(r3)` in MetroTRK's context
  restore, an invalid form objdump rejects in Broadway mode). Run time ~11 s.
- Fixes needed to get there (first run: 177 mismatches): BO validity (z bits must be zero, per
  the Programming Environments BO table; a MetroTRK string word decoded as `bc 24,...`), and two
  printer-only conventions of objdump (`mfcr rD,-1` for the absent FXM, `psq_lx`/`psq_stx` print
  rA=0 as `r0`).
- Coverage: the check covers every instruction form the game uses (195 objdump mnemonics); forms
  it never uses (`lswi`, `dcbt`, `eciwx`, ...) are decoded from the manuals but not cross-checked.

Decoder: `tools/recomp/src/ppc.h`, `ppc_decode.cpp` (reserved bits zero, else Invalid);
objdump-syntax printer `ppc_disasm.cpp` (only used for this check and listings).

## Gate 2: function discovery (passed 2026-11-10)

```bash
python -I tools/recomp/check_functions.py gamedata/extracted/DATA/sys/main.dol build/debug/wrc_recomp.exe gamedata/analysis/dtk/symbols.txt gamedata/analysis
```

Own analysis (`tools/recomp/src/analysis.cpp`, `wrc_recomp functions`), checked against dtk 1.8.4:

| Count | Value |
|---|---|
| Functions | **17,960** (dtk 17,938; 17,925 in common) |
| `.text` covered | functions 0x5236CC + config data 0x1FF4 = all 0x5256C0 bytes |
| Invalid words inside function bodies | **0** |
| Branches into another function's body | **0** |
| Jump tables | 211 (209 bounded by `cmplwi`, 4,821 entries, 2,508 case labels) |
| Functions falling through into the next | 36, all intended (save/restore helper entries, OS vector templates) |
| Differences from dtk | 35 + 13, every one listed with its reason in `config/RCJP8P/dtk_differences.txt` |
| Run time | ~8 s (debug build) |

Method, in order:
1. **Strong seeds:** entry; `extabindex` (760 functions with exact sizes, code 0x8017037C +
   0x3BDF74); `.ctors` / `.dtors`; every `bl` target; config entries.
2. **Jump tables:** `lis/addi base; rlwinm idx,2; lwzx; mtctr; bctr`, bound from the `cmplwi`
   on the index. The `lis` is often hoisted to the function start in a callee-saved register:
   searched back to the prologue. Every entry must be code near the `bctr`.
3. **Fixed point (phase A):** extents run to the next start; control flow inside each extent
   (branches, table targets); a `b` leaving the extent or into a frame prologue is a tail call;
   code after the last reachable instruction (past padding) is the next function, split in the
   same pass so long runs of vtable-only functions resolve at once.
4. **Pointer seeds (phase B):** code addresses in data (vtables, callbacks) and built with
   `lis/addi` in code, rejected when another function's flow already reaches that address
   (coincidental data values) or when the word before is not a terminator / padding.
5. **CodeWarrior shapes:** a dead `blr` after a function's final tail branch belongs to that
   function unless something points at it (empty virtual methods do).

Findings on the way (first run had 18,068 starts, 58 branches into bodies, 3 invalid words):
data blocks inside `.init` (MetroTRK vector table, `_rom_copy_info`, `_bss_init_info`); 27
jump tables missed until hoisted `lis` was handled; data words in a hash table and a 16-bit
table that equal code addresses inside switches; vtable-only functions in runs of ~35 that a
one-gap-per-pass loop could not finish; end-of-template labels in OS code (exception vectors,
system call vector) that are copy bounds, not entries. Overrides with reasons:
`config/RCJP8P/analysis.txt`.

Indirect jumps left for gate 3 (296 `bctr` without link that are not switch tables): 292 load
CTR from memory with `lwz` (function pointer / vtable tail calls), 2 are CodeWarrior's
`__ptmf_scall` (pointer-to-member calls), 1 indexes a callback array (0x80387330), 1 is a
non-returning jump in OS code (0x8013EF44). All go through the indirect-call dispatcher.

## Gate 3: code generation, dispatcher, full compile (passed 2026-11-10)

```bash
build/debug/wrc_recomp.exe generate gamedata/extracted/DATA/sys/main.dol tools/recomp/config/RCJP8P/analysis.txt tools/recomp/config/RCJP8P/hle.txt generated
```

| Count | Value |
|---|---|
| Functions / instructions translated | 17,960 / 1,341,498 (generation 11 s) |
| Generated C++ | 58 MB in 64 chunks + `funcs.h` + `dispatch.cpp` (git-ignored) |
| Compile (clang-cl `/O2`, 6 jobs, BelowNormal) | **131 s, 0 errors, 0 warnings** |
| `conduit.exe` with all guest code linked | 44 MB; `__start` 0x8000403C resolves through the dispatcher |
| Direct tail calls / fall-throughs | 1,494 / 36 |
| `switch` tables -> C++ `switch` + `goto` | 211 (default case fails loudly with the guest address) |
| Indirect jumps (`bctr`, not a table) / indirect calls (`bctrl`, `blrl`) | 296 / 8,466, all through `dispatch()` |
| Untranslated instructions | 0 (`eciwx` / `ecowx` would fail loudly; the game has none) |

HLE config (`hle.txt`, one `<address> <name>` per line): the function is replaced by
`wrc::hle::<name>(CPU&)`. A third word **`wrap`** (2026-11-14) keeps the original as
`f_<addr>_orig` and makes `f_<addr>` call `bool wrc::hle::<name>(CPU&)` first: `true` = handled
(returns to the caller), `false` = the original runs. For hooks on functions the game calls
directly (`bl`), which `register_native` cannot intercept (it only sees calls through the
dispatcher). First use: the strat VM's set-property function 0x8009E0AC (docs/STRATS_RCJP8P.md).

Shape of the output (`tools/recomp/src/codegen.cpp`, runtime contract `runtime/cpu/guest.h`):
- One `void f_XXXXXXXX(WRC_CPU_PARAM)` per guest function (`CPU& __restrict`: guest stores cannot change the registers, so the
  compiler may keep them in host registers between calls; nothing may reach a running thread's CPU another way); internal branches are `goto`s to labels
  emitted only where something branches; `bl` is a direct call; `b` to another function is a
  tail call (`f(c); return;`); a function without a terminator calls the next one.
- `bctr` with a resolved table becomes `switch (c.ctr)`; other `bctr` / `bctrl` / `blrl` go
  through `dispatch()`, which binary-searches the generated table and **fails with the target
  and caller address** when no recompiled function starts there (no interpreter fallback).
- Dev builds keep a shadow return stack: every `blr` checks that LR is where the matching call
  pointed it, so guest code that rewrites LR (longjmp, context switches, exception unwinding)
  fails loudly at the first occurrence instead of returning somewhere wrong.
- Memory: one 4 GiB reservation; MEM1 / MEM2 / locked cache are views of shared sections at
  both mirrors (`runtime/core/memory.cpp`); every access checks only for the hardware-register
  window 0xCC000000-0xCFFFFFFF.
- Float: `lfs` / `stfs` convert bit-exactly per PEM (no NaN quieting by the host); single ops
  round to single and fill both slots; `frC` of single multiplies rounded to 25 bits; FPSCR[RN]
  and [NI] mapped to MXCSR; paired-single loads / stores quantised per GQR.

## Gate 4: instruction semantics tests (passed 2026-11-10, reference model)

```bash
powershell -ExecutionPolicy Bypass -File tools\run_ppc_tests.ps1
```

`tests/ppc/semantics.py` writes 330 test functions (one instruction, or a short sequence, plus
`blr`), GNU `as` assembles them, `wrc_recomp generate-blob` recompiles them through the same
analysis + code generator as the game, `ppc_semantics` runs every vector and prints the full
state (32 GPRs, 32 FPRs both lanes, CR, XER, FPSCR, CTR, 128 bytes of memory), and the result is
compared with an independent reference model written from the manuals. Float results in the
model are exact rational arithmetic rounded once (round half even, signed zeros per IEEE 754).

**Result: 76,631 vectors, 0 mismatches.** Covered: add / subtract / multiply / divide family
with OE, Rc and carry (incl. divide by zero and 0x80000000 / -1), immediates, logic, rotates
(wrapping masks), shifts (amounts 0-63), compares into several CR fields, all CR logic, mfcr /
mtcrf / mcrxr / mcrf, loads / stores of every size and byte order, update forms, lmw / stmw,
scalar float single and double incl. fused forms, conversions, compares, sign operations,
lfs / stfs incl. single denormals, all paired-single arithmetic, merges, sums, selects,
compares, quantised loads / stores for float / u8 / u16 / s8 / s16 with scales 0, 1, 6, -1, -4,
unaligned; and control flow: counted loop, branch over code, call with frame through `bl`
(shadow return check), indirect call through `mtctr` / `bctrl` and the dispatcher.

First runs found bugs in the test harness, not the recompiler: the model lost the sign of zero
(56 vectors), and GNU `as` leaves `bl symbol` as a relocation that `objcopy` does not apply
(the call test became `bl .`, recursing until the host stack overflowed); calls are now
written PC-relative after a first assembly pass.

## Gate 5: float / paired-single behaviour against Dolphin (passed 2026-11-10)

```bash
powershell -ExecutionPolicy Bypass -File tools\run_ppc_tests.ps1
python -I tests/ppc/dolphin_run.py gamedata/analysis/ppc_tests
```

`dolphin_run.py` builds a test DOL from the same assembled cases (same addresses), a runner
stub (loads each vector's registers, calls the case, stores the state) and the input vectors,
runs it on Dolphin 2609b's **interpreter** with its own user folder (`gamedata/dolphin_user`:
GDB stub on port 55020, null video, no audio), polls the runner's done flag over the GDB remote
protocol (breakpoint stops were not reported by Dolphin's stub), reads the results and closes
Dolphin. 20,000 vectors per launch, ~1.5 s each. Dolphin is used as a black-box reference;
no Dolphin code is in the project.

**Result: 111,772 vectors (all float / paired-single cases + 64k Dolphin-only cases), 0
unexplained differences, 1 accepted** (`tests/ppc/dolphin_accepted.txt`: a ps1 lane holding a
double denormal, impossible on hardware, where Dolphin rounds twice and we round once).

What the comparison found and fixed (first run: 47,281 differing vectors in 26 instructions):
- **Estimates:** `fres` / `frsqrte` / `ps_res` / `ps_rsqrte` now use Broadway's tables, recovered
  from Dolphin's outputs alone (`tests/ppc/estimates.py`): fres 32 bins (mantissa bits 51..47)
  with base / step, single mantissa = base - (step * interp + 1) / 2 over bits 46..37, signed
  zero below the single range; frsqrte 16 bins per exponent parity, mantissa = base - step *
  interp over bits 47..37 in 2^-26 units, exponent 1023 - ((u + 2) >> 1). Fitted on a regular
  sweep (97,780 outputs), then confirmed bit-exact on 24,000 random mantissas / exponents that
  were not used for the fit.
- **NaN results:** default QNaN 0x7FF8... for invalid operations (x86 gives 0xFFF8...), input
  NaN priority frA, frB, frC, quieted; fnmadd / fnmsub keep a NaN's sign (`fixnan`, cold path).
- **fctiw / fctiwz:** a negative input that converts to 0 sets bit 32 of the result.
- **FPSCR writes:** FEX and VX are recomputed, reserved bit 20 reads 0.
- **psq_st (float type):** single denormals are stored as signed zero.
- **frC rounding to 25 bits:** counted in significant bits, so double denormals are not wiped.
- **Fused single ops:** round once to single (`fma_single`: two-sum + round-to-odd, slow path
  fma in round-toward-zero with the inexact flag); the earlier fma-in-double-then-round double
  rounded near single ties.
- The build now targets AVX2 + FMA (`-mavx2 -mfma`), so `std::fma` is one instruction (whole
  game compile 131 s -> 71 s).

Still not modelled (by choice, logged in the notes): FPSCR[FPRF] and the exception status bits
are not updated by arithmetic (104k vectors differ there; games read FPRF very rarely, revisit
if one does), floating-point exceptions (enable bits) are not raised.
