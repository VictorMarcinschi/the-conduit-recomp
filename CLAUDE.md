# The Conduit (Wii, PAL, RCJP8P) – static recompilation to Windows x64 + Vulkan

Method: skills `static-recomp` (workflow, habits) and `recomp-test-runs` (running the game safely).
Later: `recomp-pc-enhancements`, `recomp-texture-packs`; read `recomp-d3d12-backend` before Phase 6
(coherence, CP threads, pipeline caches, pacing apply to Vulkan too). A `wii-recomp` skill is
written from this project in Phase 10.

## Ground rules (2026-11-10)

1. **Nothing from the disc is committed or bundled.** Extracted files, main.dol, RELs, generated
   C++ (`generated*/`), decompiler projects, captures and logs stay git-ignored. The build needs
   your own extracted copy in `gamedata/extracted/`.
2. **No keys.** The project never decrypts. The user extracts the game partition (README).
3. **Patches / names are addresses + hashes only.** Every patch checks the bytes it expects first.
4. **Never publish anything online.**
5. **Native code only.** All guest PowerPC (main.dol + every REL) and the DSP microcode behaviour
   are translated / reimplemented at build time. No interpreter, JIT or dynarec for CPU or DSP in
   the shipped exe. Code the static pass missed fails loudly with its guest address (dev builds)
   and is fixed in the recompiler or its config, never by interpreting.
6. **No Dolphin code** (GPL) unless the project is ever made GPL – ask before it matters.
   Facts from WiiBrew / YAGCD / Dolphin docs are fine with the source noted next to them.
7. **Test runs:** ask before any visible run; default headless, bounded (timeout), BelowNormal
   priority, muted. Never kill processes we did not start. Keep the display awake during runs.
   Automated runs write into their own subfolders; never wildcard-delete the user's files.
8. **Out of scope:** online / WFC, Wii Speak, WiiConnect24 → clean "network unavailable" stubs.
9. New enhancements are opt-in, default off until they have been seen live.
10. Commit per fix: what was wrong, how it was verified.

## Layout

```
tools/recomp/      PowerPC (Broadway) -> C++ recompiler, per-title config (config/RCJP8P/)
tools/disc/        disc header / partition table reader, extraction verifier (no decryption)
tools/dol/         DOL / REL inspection
tools/ghidra/      headless Ghidra scripts
tools/gxreplay/    GX frame capture replay (Phase 5)
runtime/           memory, CPU context, scheduler, OS/IOS HLE, GX -> Vulkan, AX HLE, input
launcher/          the executable's entry point and options
tests/             differential tests (int / float / paired single)
docs/              DISCOVERY_RCJP8P.md, BOOT_RCJP8P.md, LIVE_TESTS.md, PERFORMANCE.md
gamedata/          (ignored) extracted/, analysis/, captures/
userdata/          (ignored) nand/title/00010000/52434a50/ saves, settings
```

Engine prefix: `wrc` (namespace `wrc`, env vars `WRC_*`), title only in per-title files.

## Toolchain (found 2026-11-10)

- VS 2026 Community (`C:\Program Files\Microsoft Visual Studio\18\Community`): clang-cl, CMake, Ninja
  inside the VS install; `tools\build.ps1` enters the dev shell.
- Python 3.12, Ghidra 12.1.4 (`D:\Tools\ghidra_12.1.4_PUBLIC`, JDK 21 in `D:\Tools`), MSYS2.
- Downloaded 2026-11-10 (approved), originals + SHA-256 in `D:\Tools\downloads\conduit-20261110\`:
  - dtk 1.8.4 → `D:\Tools\dtk\dtk.exe` (github encounter/decomp-toolkit).
  - Ghidra GameCube/Wii loader 1.3.1 (built for 12.1) → `%APPDATA%\ghidra\ghidra_12.1.4_PUBLIC\Extensions\GameCubeLoader`,
    `extension.properties` version bumped 12.1 → 12.1.4 so Ghidra accepts it (same API line).
  - Dolphin 2609b (portable, `portable.txt`) → `D:\Tools\Dolphin-2609b\Dolphin-x64\` (Dolphin.exe, DolphinTool.exe).
    Behavioural reference only; GPL, no code taken from it.
  - ffmpeg 9.0.2 essentials (gyan.dev, SHA-256 checked) -> `D:\Tools\ffmpeg\` (2026-11-10):
    reference decodes of Bink movies / audio checks.
  - GNU binutils 2.47 built for `powerpc-eabi` with MSYS2 UCRT64 GCC → `D:\Tools\powerpc-eabi\bin\`
    Decoder reference for Phase 2. Checked: `-M broadway` / `-M 750cl` decode psq_l / psq_st /
    ps_add / ps_madd but print `mftb` as `.long`; `-M ppc32,750cl,any` decodes both. Compare
    against `-M broadway` and re-check only its `.long` words with `750cl,any`.
    devkitPPC was not used: pkg.devkitpro.org sits behind a Cloudflare bot check.
  - Vulkan SDK 1.4.363.1 installer (LunarG-signed) downloaded; installed by hand (licence + UAC).
- Not needed: wit (Dolphin / DolphinTool extract the DATA partition).

## Where things stand

- 2026-11-10: Phase 0 started. Disc image checked: RCJP8P, Wii magic, 4,699,979,776 bytes,
  CleanRip dump info SHA-1 4243b17e…8c8d. Unencrypted partition table: update partition at
  0x50000, game partition at 0xF800000 (IOS55). Tools installed (see Toolchain).
- 2026-11-10: Phase 1 started. DATA partition extracted with DolphinTool 2609b (approved) into
  `gamedata/extracted/DATA/`; verified 352/352 FST files, sizes match, hash list committed.
  main.dol SHA-1 3f6d1553…6ac0. **No RELs**: all code is main.dol (5.4 MB text). 25 RVL SDK
  banners (build 0x4199_60831, 2008), Bink + Scaleform linked in. `CDGame.txt` is the engine's
  dev config (LEVEL_SELECT, START_LEVEL, SKIP_MOVIES, DEBUG_*): use it for test-run start points
  through a file overlay. Preliminary HLE decisions in docs/DISCOVERY_RCJP8P.md.
- 2026-11-10: Phase 1 done. dtk: 17,938 functions (99.7 % of .text), 369 named by signature.
  Every SDK banner library's init located (banner → .sdata pointer → r13 load) and in
  names_RCJP8P.txt. No NW4R. Ghidra project seeded with dtk symbols, r2/r13 set (needed for any
  small-data xref). IOS devices / NAND paths / 35 SYSCONF keys listed. BGIB containers use the
  engine's own compression; audio is engine RIFF/WAVS (likely DSP-ADPCM). All in
  docs/DISCOVERY_RCJP8P.md.
- 2026-11-10: Phase 2 gate 1 passed: decoder matches GNU objdump (`-M broadway,raw`, fallback
  `750cl,any` for mftb / lmw) on all 1,349,040 .text words, 0 mismatches
  (`tools/recomp/check_decoder.py`, docs/RECOMPILER.md). Next: function discovery (gate 2).
- 2026-11-10: Phase 2 gate 2 passed: own function discovery, 17,960 functions, all .text covered
  (functions + 0x1FF4 config data), 0 invalid words in bodies, 0 branches into bodies, 211 jump
  tables; every difference from dtk explained in `config/RCJP8P/dtk_differences.txt`
  (`tools/recomp/check_functions.py`). 296 non-table `bctr` = pointer tail calls for the
  dispatcher. Next: code generation (gate 3/4).
- 2026-11-10: Phase 2 gates 3 + 4 passed. Code generator + dispatcher: all 17,960 functions /
  1,341,498 instructions -> 58 MB C++, compiles in 131 s with 0 errors / 0 warnings, links
  into conduit.exe (44 MB). Semantics tests (`tools/run_ppc_tests.ps1`): 76,631 vectors over 330
  cases incl. control flow, 0 mismatches against the reference model. Open (needs Dolphin as
  reference, a visible Dolphin run): fres/frsqrte estimate tables (runtime uses
  exact values, logged), frC 25-bit rounding, fmadds double rounding, NaN/Inf, FPSCR bits.
  Memory with real mirror aliases is in place (runtime/core/memory.cpp). Next: Phase 3 runtime
  core (scheduler, interrupts, time base, crash reports), then Phase 4 first boot.
- 2026-11-10: Phase 2 gate 5 passed (visible Dolphin runs): 111,772 float /
  paired-single vectors on Dolphin's interpreter via its GDB stub (`tests/ppc/dolphin_run.py`,
  own user folder `gamedata/dolphin_user`), 0 unexplained differences. Fixed on the way: NaN
  rules, fctiw bit 32, FPSCR summary bits, psq_st denormal flush, force25 on denormals, fused
  single ops rounding once; Broadway fres/frsqrte tables recovered black-box from Dolphin outputs
  and confirmed on 24k unseen random inputs. FPSCR[FPRF] / exception bits not modelled (noted).
  Build now uses AVX2 + FMA. **Phase 2 complete.** Next: Phase 3 runtime core.
- 2026-11-10: **Phase 3 runtime core done.** OS internals of this SDK build decompiled and
  written up (docs/OS_NOTES_RCJP8P.md); execution model in docs/RUNTIME.md: guest threads are
  fibers on one host thread, native SelectThread / OSLoadContext / OSSaveContext, the rest of
  the scheduler stays recompiled; interrupts delivered at safe points (back-edge polls, mtmsr,
  idle wait) through the recompiled dispatcher; time base 60.75 MHz + decrementer with a
  clock thread; crash handler + thread dumps. `conduit --headless --selftest threads` passes
  (preemption, sleep/wakeup, join, interrupt wakeup, alarm via decrementer in 10.1 ms).
  Title addresses: tools/recomp/config/RCJP8P/symbols.txt. Next: Phase 4 first boot (boot
  environment the apploader / IOS set up, then __start, imports / IOS in log order).
- 2026-11-10: Phase 4 in progress (docs/BOOT_RCJP8P.md): boot environment, OSReport HLE, IPC
  mailbox + IOS HLE (STM, FS/NAND + SYSCONF + setting.txt, ES, DI from the extracted files incl.
  the game's drive check), IOS55 MEM2 layout. OSInit completes, main() runs, heaps allocated,
  3 game threads created. Stops in WPAD/WUD: Bluetooth (/dev/usb/oh1) not emulated.
  Decision 2026-11-10: **option A**, emulate the Bluetooth adapter (HCI over oh1) and a
  virtual Wii Remote + Nunchuk; the game's BTA/WPAD/KPAD stack runs unchanged. Baseline tag
  `baseline/pre-bluetooth` marks the state before it; option B may still be chosen (HLE of
  the WPAD layer) later, starting from that tag.
- 2026-11-10: **Phase 4 boot reaches rendering.** Bluetooth option A works: virtual Wii Remote +
  Nunchuk connect, authenticate (stored link key), open HID channels and initialise with WPAD
  (extension encryption still open). VI retrace, AI, DSP with native AX task protocol (lists not
  mixed yet), level-triggered IPC interrupt, GX gather pipe + FIFO + native command parser with PE
  finish / token. Headless boot: ~27 EFB->XFB copies/s, Home Button menu data loaded, no unknown
  GX command. Findings 9-14 in docs/BOOT_RCJP8P.md. Next: Phase 5 (present + frame capture).
- 2026-11-10: **Phase 5 started.** VI scanout decoded (640x448 interlaced, double-buffered XFB
  0x00F8F5A0 / 0x0101B5C0), headless screenshots (`WRC_SHOTS`, `WRC_SHOT_EVERY`), opt-in GDI
  window (live test open). GX parser split into runtime/gx/gx_core.cpp (shared with the replay);
  frame capture `WRC_CAPTURE=N[,..]` / `WRC_CAPTURE_COUNT` -> `<run>/captures/frame_N.gxcap`;
  `build\debug\gxreplay.exe <cap> [--list]` replays and checks end state, counts and memory
  coverage: 6/6 captured frames match. docs/GX_RCJP8P.md. Vulkan SDK still to be installed by
  by hand before Phase 6.
- 2026-11-10: **Phase 6 started: first picture.** Vulkan 1.3 renderer (runtime/gpu/): raw XF / BP
  state to AOT uber-shaders (transform, lighting, texgen, 16-stage TEV, alpha test), CPU vertex
  loader and texture decoder (all formats), EFB copies written back to guest memory (XFB YUYV,
  tiled textures). The strap screen renders correctly headless; gxreplay renders captures to
  PNG. Synchronous for now (~20 VI frames/s headless). docs/GX_RCJP8P.md "Renderer".
- 2026-11-10: **Input layer + menus.** runtime/input/input.cpp: pad script (WRC_PAD_SCRIPT),
  keyboard + mouse, XInput -> virtual remote (docs/INPUT.md). Headless with A presses: Nunchuk
  notice -> legal screen -> Profile Select -> Profile Name keyboard (Scaleform UI renders
  correctly); the game writes its save files to the NAND (userdata). Open: pointer mapping
  (centre pointer highlights a key up-left of centre: check IR dot geometry vs KPAD), the black
  stretch between legal screen and menu (intro movie not drawn? or loading), speed (~5 fps).
- 2026-11-10: **Full speed + pointer.** Renderer readback in host-cached memory (was write-
  combined: 25 ms per frame) -> the game runs at its own ~30 fps headless; Profile Select at
  ~25 s. Pointer calibrated to the game's cursor mapping (docs/INPUT.md), checked on 6 positions.
- 2026-11-10: **Gameplay renders, 30 fps in Release.** Disc overlay (WRC_OVERLAY) + the game's
  LOAD_TO_START_LEVEL start level 03_01 headless; Debug build 10.8 fps there, Release 30 (cap).
  Run scripts default to Release now. Mouse: left = A, right = B in menus. docs/PERFORMANCE.md.
- 2026-11-10: Live check: graphics look right; priorities now cinematics, audio, then performance
  (controls later). Movies now open (IOS reply latency fix) but freeze on the first frame until
  AX audio is mixed (Bink syncs video to audio). Function-entry trace build (`-Config Trace`).
- 2026-11-10: **Audio + movies.** Native AX mixer (runtime/audio/ax_hle.cpp) + WASAPI output;
  movies now play (Bink follows its audio). Fixed on the way: lost-wakeup race between clock
  thread and safe points (device ticks stopped), exposed by the IOS reply latency.
- 2026-11-10: **Crackle + GPU waits.** Audio block-boundary clicks were buffers played twice
  while the AI clock caught up (fix: a block waits for the game's AIInitDMA, finding 19).
  EFB copies to textures stay on the GPU (encode / decode compute passes, write-back at the
  frame's resolve point): GPU waits per frame 28 -> 2, level 03_01 ~19 -> ~27 fps headless.
  Other programs sharing the GPU skew timings (docs/PERFORMANCE.md).
- 2026-11-10: **CP thread, 30 fps in 01_01 / 03_01 headless.** GPU-side tiling of copies, clock
  thread signalled only when needed, sampling profiler (`WRC_PROFILE=<start>:<s>`), and the GX
  command processor on its own thread (`WRC_CP_THREAD=0` = old synchronous path). Game thread
  now ~36 % idle in the game's own frame limiter. Live test pending (docs/LIVE_TESTS.md).
- 2026-11-11: **Controls + scope.** Scope zoom depth of field fixed (depth EFB copies, Z textures,
  fog). Menu / gameplay bindings follow the game's flags (level loaded 0x80624A90, paused
  0x80624A64). Direct mouse aim (crosshair centred, 1:1) on by default with real input devices
  (`WRC_DIRECT_AIM=0` off; headless keeps the pointer model). Key layout in
  docs/INPUT.md. Resolutions up to 4K / fullscreen / 60 fps in progress in its own session.
- 2026-11-11: **PC display options, all opt-in until seen live** (docs/PERFORMANCE.md,
  docs/GX_RCJP8P.md "Internal resolution and presenting", docs/LIVE_TESTS.md). `WRC_FPS=60`: the
  engine's own 60 fps mode (a setting word, dt is measured time; game clock x1.00 of wall time,
  55-60 fps headless in 01_01 / 03_01 on a shared machine). `WRC_RES_SCALE=n|720p|1080p|1440p|4k`:
  internal resolution up to 8x, CPU-visible copies stay native. Window: Vulkan swapchain presenter
  when scaled (`WRC_PRESENT=gdi|vulkan`), borderless fullscreen F11 / Alt+Enter /
  `WRC_FULLSCREEN=1`. Visible runs at 4K / 60 / fullscreen: picture path works, 59-60 fps
  in quiet scenes, firing 41-45 -> 54-58 after cutting the scaled-copy passes; the scope zoom
  still drops to ~40-47 (mid-frame GPU waits for depth copies). Early submits (GPU works while
  the CP records): 4K corridor 45-48 -> 55-56 fps headless on a loaded GPU. A visible run on a quiet GPU:
  corridor and firing 60 fps at 4K, only the scope zoom dropped (41-56); depth copies now on the
  GPU path (no mid-frame waits when zoomed), to be confirmed live (docs/PERFORMANCE.md). Pad scripts for visible runs must stop pressing A before gameplay (~25 s
  with the 03_01 overlay): A is jump.
- 2026-11-12: **Ray-traced ambient occlusion, opt-in** (`WRC_RT_AO=1`, F6 toggles; docs/GX_RCJP8P.md
  "Ray-traced ambient occlusion"). runtime/gpu/rt.cpp: ray queries, per-frame view-space scene from
  the world pass's opaque draws, a view-space normals target, AO applied before the first blended
  draw. World pass / weapon pass told apart by structure (the weapon is its own pass after a depth
  clear with another projection). Headless: validation clean, off = byte-identical picture, 0.5 ms
  GPU at 1x, 0.9 ms at 4K / 60. Visible run visrtao1 (4K / 60 fullscreen): looks good, F6 works,
  0.7-1.2 ms GPU; still opt-in. The Windows cursor is now hidden over the focused game window
  (F1 shows it). **Bounce light** on top (`WRC_RT_GI=1`, F7): the scene carries materials (base
  texture, UVs, baked colour) and AO rays give back the occluder's albedo; no extra cost; live check (run
  visrtgi2): subtle but visible, stays opt-in. **Shadows / reflections: nothing to attach to in 03_01** (survey in the doc): all light
  is baked into vertex colours (two 9 % fill lights only), and the "environment map" most
  materials sample is a lit-sphere bump-lighting lookup, not a reflection. Eight more levels surveyed
  (rtsurvey-*): no sun anywhere, but local point / spot lights with distance attenuation in 01_01
  (red / blue beacon) and 04_01 (cyan): the only thing ray-traced shadows could attach to.
  **Shadows of those local lights** built (`WRC_RT_SHADOWS=1`, F8, alone or with the AO; doc section
  "Shadows of the game's local lights"): lit draws run their TEV twice (with / without the local
  light) into a third target, one ray per pixel to the light, the blocked part of the colour is
  taken away. 01_01 draws its scene in two world passes (found here; AO / bounce did nothing there
  before): both are traced now, at a cost (4K / 60 headless in 01_01: off 59 fps, shadows alone
  53-60, all three 51). Visible run visrtsh1 (4K / 60 fullscreen, all three on): looked good,
  median 59.6 fps, lowest 5-second interval 54.8; stays opt-in. The scene and normals are the base for
  ray-traced shadows / reflections / bounce light (limits listed in the doc).
- 2026-11-12: **PC additions are the defaults** (decided after seeing each live). Windowed
  runs fill unset switches with 60 fps, `WRC_RES_SCALE=auto` (the monitor's height: 2160 -> 5x),
  borderless fullscreen and the ray-traced AO / bounce light / shadows; each switch still turns its
  feature off, `WRC_PC_DEFAULTS=0` skips them all (launcher/main.cpp `apply_pc_defaults`). Headless
  runs keep the console defaults so automated checks stay comparable. Mouse look / direct aim were
  already default. Next: packaging a distribution (installer / uninstaller) in its own session.
- 2026-11-12: **Packaging: setup.exe wizard + uninstaller** (docs/PACKAGING.md), an existing
  wizard design adapted. `tools\installer\make_package.ps1` -> `package\The Conduit\` (151 files, 1.9 MB, zip 0.7 MB, git
  archive HEAD, Wii refusal list, -SelfTest). Engine setup.ps1: 6 steps (VS + Vulkan SDK + wrc_recomp, the user's
  DATA partition copied / in place with all 357 files SHA-1 checked, recompile, Release build, icon from the
  disc's opening.bnr); uninstall keeps saves and game files unless unticked, HKCU Settings > Apps entry. Automated
  dry run passed (install 2.5 min at -j 3, headless boot 30 fps, both uninstall modes). Defender flagged one build
  as Trojan:Win32/Bearfoos.A!ml after a ping/rd self-delete chain (removed; none since); signing / MS
  submission not decided. Live test of the wizard by hand pending (docs/LIVE_TESTS.md).
