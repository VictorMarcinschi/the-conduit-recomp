# The Conduit (Wii, PAL, RCJP8P) – static recompilation to Windows x64 + Vulkan

Method: skills `static-recomp` (workflow, habits) and `recomp-test-runs` (running the game safely).
Later: `recomp-pc-enhancements`, `recomp-texture-packs`; read `recomp-d3d12-backend` before Phase 6
(coherence, CP threads, pipeline caches, pacing apply to Vulkan too). A `wii-recomp` skill is
written from this project in Phase 10.

## Ground rules (2026-11-10)

1. **Nothing from the disc is committed or bundled.** Extracted files, main.dol, RELs, generated
   C++ (`generated*/`), decompiler projects, captures and logs stay git-ignored. The build needs
   your own extracted copy in `gamedata/extracted/`.
2. **No keys.** The project never decrypts. The user extracts the game partition (README); for a disc image the setup
   runs the user's own DolphinTool.exe.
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
frontend/          TheConduit.exe, the launcher (menu, settings, set-up; no game code)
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
- 2026-11-14: **Ray-traced reflections, opt-in, on main since the evening** (`WRC_RT_REFL=1`, F9
  toggles, F5 debug views; docs/GX_RCJP8P.md "Ray-traced reflections"; not in the PC defaults). Materials
  are inferred per draw (runtime/gpu/materials.cpp): the game's own bump + specular stages mark painted /
  metal surfaces, plain grey textures reflect as floors where they face up, texture statistics give
  the roughness; `tools/recomp/config/RCJP8P/materials.txt` (hashes + numbers) and a `WRC_MATERIALS`
  file override per texture; `WRC_MAT_SURVEY=1` dumps what a run draws. One ray per reflective pixel; a
  hit shows the frame's own colour when it is on screen, else base texture x lightmap x the draw's TEV
  gain (found: walls / floors are lit by lightmap textures, not vertex colours; the TEV is evaluated
  on the CPU for the gain). The view matrix is recovered per pass (most used position matrix). Fixed on
  the way: the traced pass of 02_01 ended after 342 triangles at an early blended sky layer (now
  102,713; this hid the AO there too). Headless: off and AO + bounce + shadows byte-identical to main,
  validation clean in 7 levels, 4K / 60: 60 fps alone in 01_01 / 02_01, 57-60 with all four in 01_01.
  Only what is drawn this frame is reflected (stage 2: geometry kept across frames in world space).
  Live run visrefl1 (02_01, 4K / 60, all four): "many textures are smudged": the reflection was
  blended over the textures; now only what is brighter than the surface is added (shown at 4K on
  that run's two captures, old against new). Run visrefl2: carpet floor, bags and NPC suits came
  out shiny: the texture-statistics rules cannot tell a steel door from a suit. Now strict:
  nothing is metal or a glossy floor without a table entry, grainy base / bump textures and
  anything with its own model matrix (characters, props) stay matte, reflections are sharp and
  traced at the internal resolution. Little reflects by default; real reflective surfaces come
  from the table, per texture and level. `WRC_SHOT_HIRES=1 WRC_RES_SCALE=4k` on gxreplay gives
  4K pictures of a capture to judge by (`WRC_RT_WORLD_PREV=300` for 02_01 frames). Run visrefl3:
  the security gate mirrored the sky dome where the level was not drawn (the sky now gives nothing
  off screen), and a screen-filling mirror at 5x cost 35-38 fps (reflections at 3x the EFB now).
  **Stage 2**: the level's static draws are kept in world space once seen (a second bottom-level
  structure instanced with the view matrix, reflection rays only; dropped after a minute unseen
  or at a loading screen), so mirrors show what is outside the view; no measurable cost.
  Live run visrefl4 (02_01, 4K / 60, all four): "looked good". Stays opt-in, on the branch.
  Material table, first round: 93 entries (metal, polished floors, marble, varnished wood, cars)
  from a survey of 43 start points (799 textures, 623 candidates judged on contact sheets); the
  kept geometry takes a draw only when it comes again in a later frame (05_03 animates level
  geometry). Checked on 4K replays; live look open (04_01, 06_05). Not covered: 98 sub-levels
  without a surveyed start point, glass (blended draws). Method for another round:
  `WRC_MAT_SURVEY=1` runs, then contact sheets with `tools/materials/review.py`.
  Live run visrefl5 (04_01): white suits and no direct aim (not this branch; fixed on main and
  merged in), and a distorted floor reflection: a stretch of marble floor has vertex normals bent
  up to 64 degrees for the game's own gloss, so its mirror rays went into the floor. Floors are
  now mirrored about the world's up wherever the depth picture says the surface faces up
  (`shaders/rt_surface.glsl`); found by bisecting the scene's draws on a 4K replay
  (`WRC_RT_SCENE_LOG` / `_SKIP` / `_DUMP`, debug views 5 and 6). Branch = main + reflections
  since that merge. Live run visrefl6 (04_01, merged build): "looks better, but performance is
  really down; the house walls should not be reflective, they are stone walls". Stone (ten
  marble / granite / terrazzo entries) is "floor" now (facing up only) and the rules make nothing
  reflect any more (`WRC_MAT_INFER=1` brings them back as a hint): only table entries reflect.
  The run's frame rate (39-60) swung on a standing view with the ray tracing flat at 1.1-1.3 ms
  while other sessions' games were on the GPU. Measured with the GPU free (headless 04_01, 4K / 60):
  58-60 fps everywhere except the lobby's mirror floor, where off is 53-60, the three older
  effects 51-57 and all four 45-56. The lobby is limited by the command processor's thread
  (decode + record + waiting for the GPU at the frame's XFB copy: 12 ms off, 14 three effects,
  16-17 all four), profiled with the new `WRC_PROFILE_THREAD=cp`. Two cuts (per-draw constants
  in `rt::scene_add`, no reflection passes where nothing reflects; pictures byte-identical)
  gained at most 1-2 fps there. The lever left for every effect is not waiting for the GPU at
  each frame's end (renderer frame hand-over; docs/GX_RCJP8P.md; its own session).
  Live run visrefl7 (04_01, GPU free of other games): "looked good", walls and frame rate
  (median 58.6 fps, lowest 5 s 48.7). **Merged into main** (fast-forward to 7e6945b, approved after
  that run; main's Release rebuilt: replays byte-identical to the references with
  effects off, AO + bounce + shadows and all four, headless 04_01 clean). Reflections stay opt-in
  (not in the PC defaults). With `WRC_FRAME_DEFER=1` the picture hashes are the same as without
  on four captures, eight frames each, all four effects. Live run visrefl9 (main's build, 04_01,
  all four plus frames in flight): "looked good", median 59.8 fps over 270 s of play.
  A worktree of the branch `rt-reflections` (now equal to
  main) still exists with junctions to the main checkout's `gamedata`, `generated`,
  `generated_tests`, `userdata`: remove the junctions before removing the worktree.
- 2026-11-14: **Dead enemies stay, opt-in** (`WRC_KEEP_BODIES=1`, docs/STRATS_RCJP8P.md). The AI death
  script decomposes the body ~4 s after death (`ass_MaterialChange` -> `death_decompose`, dust, decay
  sound, shadow fade) and `ass_Remove`s it ~3 s later; runtime/os/corpses.cpp skips those natives for
  bodies, keeps a quarter of the 1023-strat pool free (oldest bodies released). Strat list / flags /
  class bits written up; dev census, teleport and aim helpers to get kills in headless runs. Headless
  A/B in 02_01: body kept and intact. Live runs found two more parts of the death script: the suit's
  `death_decomposeB` material and an alpha fade written through the VM's set-property function
  (0x8009E0AC, now wrapped by the recompiler's new `wrap` HLE form). **Seen live (livebodies3): looked
  right**; made a PC default in windowed runs (`WRC_KEEP_BODIES=0` off, setup
  `-PcOff bodies`; no wizard checkbox yet). F12 captures fixed (they were never written).
- 2026-11-14: **Frames in flight, opt-in** (`WRC_FRAME_DEFER=1`, docs/PERFORMANCE.md "The wait at the
  frame's XFB copy"). The 2-4 ms the CP thread waits for the GPU at each XFB copy is the game's own
  wait too: it sends a draw done right after the copy and sleeps until it is answered. With the
  switch the frame goes to the completion thread with a fence, that draw done is answered once the
  frame's own tokens are, and the game builds the next frame while the GPU finishes (one frame in
  flight; rings and command buffers in two halves). Tokens must not cross the frame boundary: the
  engine numbers them from 0 per frame and compares by value (a first version hung the game).
  Headless at 4K / 60: 04_01's lobby 52-53 -> 60 fps, with AO + bounce + shadows 49 -> 59, the scope
  in 03_01 57 -> 60; off is byte-identical to before on six captures, on draws the same pictures
  (8 frames each, validation clean). **Seen live (visdefer1, 4K / 60 fullscreen): "All stable"**, 58.6-60.0
  fps rendered in every 5-second window; still opt-in at that point. Open: the presenter shows ~57.4 of
  the 60 rendered frames per second, with or without the switch.
- 2026-11-14: **VI retrace at 59.94 Hz again.** It ran at 59.0 (the device ticks re-armed from when
  they ran, so each retrace's lateness added up), which cost the screen a frame a second. The VI tick is
  now steady (`WRC_VI_STEADY=0`: as before); headless: 59.94 retraces per second, game clock and audio
  unchanged. The presenter's log line counts retraces / copies / copies never shown for the rest of the
  gap. Live run visvi1: 60 retraces per second, shown frames median 57.4 -> 59.0; the rest is two
  copies in one retrace interval (jitter), not a slow present. `WRC_PRESENT_AT_COPY=1` (opt-in) shows
  each copy when it is made (the display runs at 239 Hz); live run visatcopy1: every frame made was
  shown, median 59.8 shown for 59.8 rendered. Verdict: "Smooth, keep it": `WRC_FRAME_DEFER` and
  `WRC_PRESENT_AT_COPY` are PC defaults in windowed runs (each `=0` off, setup `-PcOff frames,present`). `WRC_PROFILE_THREAD=cp`, `WRC_XFB_HASH=1`
  and `gxreplay --bench` are on main.
- 2026-12-23: **RecompLauncher support, release v0.1.0** (docs/PACKAGING.md "RecompLauncher"). Releases are a
  portable zip `TheConduitRecomp-<version>-Windows-x64.zip` (no installer; setup.exe only with `-WithWizard`)
  with `recomplauncher.json` (schema-valid) and `TheConduit.exe` (tools/play) at the top. The launcher's setup
  step `TheConduit.exe --prepare --game=<folder>` runs `setup.ps1 -Launcher` (progress lines, wrong-input,
  "Already built" by a release stamp); starting passes `--set=WRC_*` settings and puts saves / logs in
  `RECOMPLAUNCHER_DATA`. Checked in a fresh unpacked release: wrong folder, full setup (exit 0), rerun 0.5 s,
  headless start. Live check in RecompLauncher itself pending (docs/LIVE_TESTS.md).
- 2026-12-24: **Zoom aim, ray tracing opt-in, vertex loader** (after a player report). Direct aim scales with the
  view angle (docs/INPUT.md). Ray tracing is no longer a PC default (`WRC_RT_AO/GI/SHADOWS=1`, launcher settings,
  setup `-PcOn`). Vertex loader 3x faster, pictures identical, but the 04_01 lobby (~50 fps headless at 4K) is limited by
  the game thread, next to look at (docs/PERFORMANCE.md, last section). Zoom aim seen live
  (visgamethread at 60, visfps30 at 30 fps): "Same, both good". Live look at the ray tracing default still open.
- 2026-12-24: **Game thread: 13-15 -> 8-9 ms of work per frame in the 04_01 lobby** (docs/PERFORMANCE.md, last section):
  polls with interrupts off no longer redo the safe point (385,000 -> 4,000 per second), alarms already due skip the
  clock thread, float / psq helpers inline in guest.h, table dispatch. PowerPC tests 0 mismatches.
  Seen live (visgamethread, 4K / 60: median 59.9 fps, lowest 5 s 57.2, one audio underrun).
- 2026-12-25: **USA version (RCJE8P) supported** (docs/USA_RCJE8P.md). Compared with a real USA disc: main.dol is
  byte-identical, only `CDGame.txt` (PAL / REGION), boot.bin and fst.bin differ. Runtime takes title ID, TV format, SYSCONF
  and setting.txt from the game ID; setup and `verify_extract.py` check every file against the disc's own hash list
  (`config/RCJE8P/extract_sha1.txt`). Headless with the real files: setup, menus, profile save + reload, 03_01 played at
  30 fps. Seen live (visusa1, 4K / 60 fullscreen, 4 minutes: movies, new profile, mission 1): "Good".
- 2026-12-25: **Level files in RAM, a PC default** (`WRC_PRELOAD=0` off, launcher setting, setup `-PcOff preload`, docs/PERFORMANCE.md last section), after a player
  report of 80 % drive and GPU load. The game streams 2-3 32 KB reads per second in a level: now 0, for +460 MB of
  memory. Too little to explain 80 %: the player's drive load is unexplained. GPU: 59-93 % busy at 4K on
  the RTX 5080, 31-42 % at 1080p (capped at 60, no runaway loop). Seen live (vispreload1, 03_01): "Good"; a change of chapter not yet seen live.
- 2026-12-25: **GPU load -37 % at 4K** in 04_01 (11.0 -> 6.9 ms per frame headless, pictures bit-identical;
  docs/PERFORMANCE.md last section). The EFB copies were only 14 % of the frame; the draws were the cost.
  Vertex / state rings in video memory (default, needs resizable BAR, `WRC_VRAM_RINGS=0` off) and pixel shaders
  specialised per material in the background (`WRC_SHADER_SPEC`, a PC default since live run visspec2, "Good"; `=0` off,
  launcher setting, setup `-PcOff shaders`). `WRC_GPU_PROFILE=1`
  times each kind of pass in `gxreplay --bench`.
- 2026-12-25: **Input after a long pause fixed** (docs/INPUT.md "After a long pause"): WPAD disconnected the
  virtual remote after 5 minutes without a change; its sleep timer is now 0, and a button press reconnects a dropped
  remote. Checked headless (310 s idle) and live (visidle2, over 11 minutes).
- 2026-12-25: **Idle pause menu, a PC default** (`WRC_IDLE_FPS=20`; `=0` off, launcher setting, setup
  `-PcOff idle`; docs/PERFORMANCE.md "Paused and idle"): the pause menu
  costs more GPU than play (whole scene + blur: 9.0 against 5.0 ms at 4K). After 30 s without input the
  engine's own 20 fps mode: GPU busy 54 % -> 17 % headless. Live run visidle2: 20 fps while idle, 60 at the first input.
- 2026-12-25: **Button pictures, F1 controls map, launcher** (docs/PROMPTS.md, docs/LAUNCHER.md). `WRC_PROMPTS` (a PC
  default, `=0` off): the UI's Wii Remote pictures become keys, Xbox or PlayStation buttons of the device used last, found by
  content hash. One table of bindings (runtime/input/bindings.cpp, `WRC_KEYS` / `WRC_PAD`), DualShock / DualSense over HID, F1 shows the
  controls (F2 now frees the mouse), E recognises the crate prompt (the hook compared the wrong words). `TheConduit.exe`
  is a launcher now (`frontend/`, replaces tools/play): play, settings, rebinding, set-up; `userdata/settings.ini`, read
  by windowed runs only. Checked headless (hints in 03_02, menus, every launcher page as PNG). Seen live (01 / 02, 13.6 minutes, keyboard): "Looks good"; E opens crates.
  That run ended in a crash, fixed: kept bodies (45 KB each) filled the package's 1.8 MB strat heap; the oldest are
  now released while under a quarter of it is free (docs/STRATS_RCJP8P.md "Heap guard").
- 2026-12-25: **Memorial fight drop (46-58 fps): not the kept bodies** (docs/PERFORMANCE.md last section). Whole runs are fast or slow:
  10 of 23 headless runs dipped below 55 fps, 0 of 7 with one logical processor per core, so likely two busy threads
  sharing a core. `WRC_ONE_PER_CORE=1` (opt-in, CPU sets); live run visonecore: "Looks and performs well". The profiler sampled in step with the guest's
  alarms (interrupts 40 % shown, 2.5 % real), fixed. Cheaper GX gather pipe and interrupt returns.
- 2026-12-25: **1 fps after a checkpoint reload in chapter 04 fixed** (docs/PERFORMANCE.md last section): an effect copies a screen
  rectangle of a new size nearly every frame, and the renderer kept the images of every size (~10 MB each at 4K) until the 16 GB
  card was full. Copy textures now have a budget, least recently used released first. Headless from the live save: 15.1 -> 5.5 GB, 60 fps.
  Live run viscopies (12.7 minutes, with a reload): never below 57 fps, "Looked good".
- 2026-12-25: **Pictures in menus name inputs that work there** (docs/INPUT.md "In menus"): "1 View Player Stats" on Mission Completed did
  nothing (nothing sent Z in menus; pictures for 2 and pad C were wrong too). `menu_binding` in bindings.cpp feeds input, pictures
  and F1; `--selftest menus` presses what each picture names (385 inputs, 0 wrong). The real end screen is to be seen live.
- 2026-12-25: **Release v0.2.0**: launcher, button pictures, USA disc, GPU load, idle and memory fixes (everything since v0.1.1).
- 2026-12-26: **Quit to Desktop in the main menu, a PC default** (`WRC_QUIT_MENU=0` off, launcher setting, setup `-PcOff quit`; docs/INPUT.md "Quit to Desktop"): one more
  `vAddButton` in the title menu's Flash movie, its answers caught at the ExternalInterface callback; the launcher closes too. Checked
  headless; live run from the launcher: game and launcher closed together. "It looked good".
- 2026-12-26: **Release v0.2.1**: Quit to Desktop in the main menu.
- 2026-12-28: **Broken textures / lighting after ~30 minutes fixed** (player report; docs/PERFORMANCE.md last section): textures were never released and the table of
  4,096 descriptors ran out, faster with checkpoint reloads. Least recently used ones are now released above 2,048 (`WRC_TEX_BUDGET`). Checked headless with a
  small table (`WRC_TEX_TABLE`); a long live run is pending (docs/LIVE_TESTS.md).
- 2026-12-28: **Release v0.2.2**: the texture table fix. The long live run was still open when it was published.
- 2026-12-30: **Setup takes disc images and archives** (docs/PACKAGING.md "Disc images and archives"): ISO (also CleanRip's parts), WBFS, RVZ and others through the
  user's own DolphinTool.exe, ZIP / 7z / RAR with an image or the extracted folder; launcher, RecompLauncher inputs, wizard. Checked with real PAL and USA dumps
  (`E:\games\Dumps\Wii`). Files are hashed before they replace any: DolphinTool returns 0 for a truncated image. Works in RecompLauncher (by hand).
- 2026-12-30: **Setup installs missing build tools** (docs/PACKAGING.md "Installing the build tools"): Visual Studio Community, the Vulkan SDK, Dolphin; opt-in, the player
  accepts the licences (a tick, "Accept and install", `y`), downloads checked by signature / pinned SHA-256. Checked with stand-ins for the installers; a real run on a PC without them is pending.
- 2026-12-30: **Release v0.3.0**: disc images, archives and build tools in Set Up. Package from a clean clone when `package\The Conduit` holds a set-up game (make_package deletes it).
- 2027-01-01: **"Everything is ready" without Play** (issue 5; docs/LAUNCHER.md): the launcher now finds the game files in any folder below `gamedata\extracted`, as setup.ps1 does, and
  says ready only when Play will appear. Checked with a stand-in for setup.ps1; the player's own WBFS case is not explained yet.
- 2027-01-01: **Game thread -9 % in the memorial fight** (GitHub issue 6, slow CPU; docs/PERFORMANCE.md last section): generated functions take `CPU& __restrict`,
  GX writes inline, native memset loop and matrix product (`--selftest natives`). Headless only; not seen live, no slow PC to check on.
- 2027-01-01: **Guest code tuned from recorded play, build options, off** (`WRC_PGO`, `WRC_THINLTO`; docs/PERFORMANCE.md last section): scene drawing another
  11-16 % down headless, also in a level that was not recorded. Not in releases: the profile would have to ship and needs the same or a newer clang.
- 2027-01-01: **Set Up builds the tuned guest code** (docs/PACKAGING.md step 5): the recording is committed (`tools/recomp/config/RCJP8P/guest.profdata`, `tools\build.ps1 -Tuned on|off`),
  with a fallback to the normal build when the compiler cannot read it or the tuned build fails (`setup.cmd -NoTuned`: never). Checked with the real setup in a copy; only clang 22 tried,
  not seen live, not released. A dev build stays untuned unless asked.
- 2027-01-01: **Release v0.3.1 prepared** (not published): faster game thread, tuned guest code, launcher "ready" fix.
- 2027-01-01: **Release v0.3.1** published. Issue 5 still not reproduced (v0.3.0 with a real WBFS ends with Play); best lead: run from a temporary folder that was deleted.
  After the release: the launcher warns there, and Set Up works in folders with `[ ]` in the name (`-LiteralPath`; escaped `file(GLOB)`). Not released.
- 2027-01-02: **Release v0.3.2 prepared** (not published): `[ ]` in folder names, warning in a temporary folder.
- 2027-01-02: **Release v0.3.2** published. **Right stick settings** (issue 7; docs/INPUT.md "Direct aim"): `WRC_STICK_SPEED` (degrees/s), `WRC_STICK_CURVE=1`, `WRC_STICK_INVERT=1`,
  launcher and RecompLauncher settings; mouse sensitivity no longer changes the stick. Defaults as before (80, even) until tried live with a controller. Not released.
- 2027-01-02: **Release v0.3.3 prepared** (not published): right stick settings.
