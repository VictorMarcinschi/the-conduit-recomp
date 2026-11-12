# Live tests

Things only a live (visible) run can check (feel of the aim, picture vs Dolphin, audio sync). Each entry:
what to test, where, which switch, what result means what, status.

## Open

- **Installation wizard and uninstaller by hand** (2026-11-12, docs/PACKAGING.md). Build the package
  (`powershell -ExecutionPolicy Bypass -File tools\installer\make_package.ps1`), copy
  `package\The Conduit` to a new folder (for example `D:\Games\The Conduit`) and double-click
  `setup.exe`. Go through it as a user would: the prerequisites page (all green here), the game files
  page (point "Copy" or "Use where they are" at an extracted DATA folder; the status line should
  say main.dol verified), the options page (leave all ticked = the PC defaults), Install, then on the
  Ready page leave the desktop / Start-menu / Settings > Apps boxes ticked. Check: the desktop
  shortcut shows the ASE emblem from the disc's banner and starts the game fullscreen at 60 fps
  (a visible run: your call); "The Conduit for Windows" is in Settings > Apps. Then uninstall from
  Settings > Apps: both keep boxes ticked by default; untick the saves and see the "cannot be
  undone" question; the folder should keep only `userdata` / `gamedata\extracted` and
  README-kept.txt (or vanish with nothing kept), shortcuts and the Apps entry gone. Report anything
  unclear in the texts, clipped at your DPI, or a step that took much longer than the page says.
  Status: open (automated dry run passed, see docs/PACKAGING.md "Verification").

- **PC defaults** (2026-11-12). `tools\boot_visible.ps1` with no `WRC_*` variables set now
  starts fullscreen at the monitor's resolution, 60 fps, with the ray-traced AO / bounce light /
  shadows on (log line `PC defaults (WRC_PC_DEFAULTS=0 off): ...`). Check it looks like the
  earlier 4K / 60 runs; `WRC_PC_DEFAULTS=0` gives the console behaviour back. Status: open.

- **Ray-traced ambient occlusion** (2026-11-12, opt-in). `$env:WRC_RT_AO='1'` (plus the usual
  `WRC_RES_SCALE=4k`, `WRC_FPS=60`, `WRC_FULLSCREEN=1`), then `tools\boot_visible.ps1`. **F6**
  switches it off / on in place. Expected: soft darkening where surfaces meet (pipes on walls,
  wall / ceiling edges, behind barrels and crates, door frames); nothing on the weapon, the HUD,
  particles or lamps; no shimmer when turning; the 5-second log line shows `RT AO ~0.9 ms GPU`.
  Report: too strong / too weak / too wide (`WRC_RT_AO_STRENGTH`, `WRC_RT_AO_RADIUS`), any
  flicker, dark halos around objects, dark patches at the screen edges, frame-rate drops in
  fights and in the scope. Status: live run visrtao1 (2026-11-12, 4K / 60 fullscreen): looks
  good, F6 works. Its frame-rate dips (52-57 fps in places) also happen without AO (run
  visrtao1-off: mean 58.6 against 58.5 fps, lowest interval 40.9): not caused by it.

- **Ray-traced bounce light** (2026-11-12, opt-in). `$env:WRC_RT_AO='1'; $env:WRC_RT_GI='1'`,
  **F7** switches it off / on (F6 still switches the AO). Expected: where the AO darkens, the
  shading is a little lighter and takes the colour of what is next to it (yellowish beside the
  floor stripe, bluish at the painted wall base). It is a small effect. Report: worth keeping or
  not, any colour that looks wrong. Status: live run visrtgi1 (2026-11-12, 140 s, 4K / 60) ran
  with it on throughout, F7 not pressed. Run visrtgi2 (149 s, 67 F7 toggles): live test: "the effect
  is subtle, but visible". F7 works; 0.83 ms GPU with the AO, mean 59.1 fps. Stays opt-in.

- **Ray-traced shadows of local lights** (2026-11-12, opt-in). `$env:WRC_RT_SHADOWS='1'` (with or
  without `WRC_RT_AO` / `WRC_RT_GI`), level 01_01 (`$env:WRC_OVERLAY` =
  `userdata/overlay/level01_01`): the tunnel with the red / blue rotating
  beacon at its far end. **F8** switches the shadows off / on. Expected: the beacon's red and blue
  sweep no longer shines through the wreck, the ribs and pipes: walls behind them keep their own
  colour while the lit parts still flash; soft edges; nothing changes away from the beacon or in
  levels without such lights (03_01). Report: shadows that look wrong (lit patches that should be
  dark or the reverse, flicker as the beacon turns, hard or noisy edges), frame rate. Status:
  **seen live 2026-11-12** (run visrtsh1, 4K / 60 fullscreen, shadows + AO + bounce): live verdict: looked
  good; F8 / F7 / F6 all used; median 59.6 fps, lowest 5-second interval 54.8. Stays opt-in.

- **Mouse cursor hidden over the game** (2026-11-12). The Windows cursor is not drawn over the
  focused game window (gameplay and menus; the game draws its own pointer); F1 shows it until
  the next capture. Status: live run visrtao1: good.

- **First rendered screens** (Phase 6, 2026-11-10). `tools\boot_visible.ps1 -Seconds 60`.
  Expected: black while loading, a white screen, then the Wii Remote strap screen (hand with
  remote, "Put on and tighten the wrist strap ...", Nintendo logo) fading in, 16:9 with white
  bars left / right, then "A Nunchuk is required to play this game." (Nunchuk drawing in a light
  blue panel). Slower than the console for now (each EFB copy waits for the GPU). Report:
  anything wrong in the picture compared with what the console / Dolphin shows. Status: open.

- **Keyboard / mouse / pad in the menus** (2026-11-10). `tools\boot_visible.ps1 -Seconds 300`,
  bindings in docs/INPUT.md (Space / Enter = A, mouse = pointer, Xbox pad A / right stick).
  Expected: A gets past the Nunchuk notice (~10 s now), Profile Select, name keyboard; the game's
  cursor sits under the mouse. Report: does the cursor follow the mouse exactly, do keys / pad
  buttons react. Status: live run 2026-11-10 showed nothing past the first screens (it was the
  ~5 fps renderer: fixed, full speed now); pointer calibrated headless (ptr3: cursor lands where
  pointed, 6 / 6 positions). To try live again.

- **Gameplay, level 02_03** (2026-11-10). The run that went dark (live0203) is fixed headless.
  To confirm live: no black 3D view during play; colours / bloom look like the console.
  Status: open.

- **Sound and movies** (2026-11-10). `tools\boot_visible.ps1 -Seconds 300` (sound on in visible
  runs). Expected: the Conduit emblem movie and the attract movie play with sound after the legal
  screen; menu / gameplay sounds. Report: missing or distorted sound, wrong pitch / speed, left /
  right swapped, crackles, movie and sound out of sync. Also `logs\audio\boot60.wav` (headless
  recording of the boot). Status: open.

## Done

- **Window opens and closes cleanly** (Phase 5, 2026-11-10). `tools\boot_visible.ps1 -Seconds 30`
  (or `build\debug\conduit.exe --seconds 30` without `--headless`): a 1280x720 window "The
  Conduit (recompiled)" with a uniformly green 16:9 picture (empty XFB until the Phase 6
  renderer). Runs: win1 green **with flicker** (paint filled the window black, then drew the
  frame onto it directly ~60 times a second); fixed by composing off-screen (commit 2a29119).
  win2: window closed the window by hand at 28.2 s, program ended cleanly, no process left.
  **Verdict 2026-11-10: "All good now"** (green, no flicker, close works).

## Audio crackle + GPU waits (2026-11-10, to confirm live)
- Play a few minutes of a level with sound: the block-boundary crackle should be gone (finding 19
  in BOOT_RCJP8P.md). If anything still clicks, note when (shooting, music, movies).
- Frame rate in level 03_01 should be clearly better (EFB copies to textures stay on the GPU).
  Anything that looks wrong (black or stale screens on monitors, scopes, colour grading):
  try again with `WRC_EFB_GPU_TEX=0` and note whether it differs.
- Best with other GPU-heavy programs closed.
- The GPU command processor now runs on its own thread. If geometry flickers, stretches or
  textures look stale for a frame, run once more with `WRC_CP_THREAD=0` and note whether it is gone.

## Mouse look (2026-11-10, opt-in, to confirm live)
- Run with `WRC_MOUSELOOK=1`; click into the window to capture. Check: turning speed
  (`WRC_MOUSE_SENS=0.5` / `2`), left click fires, Esc opens the pause menu with a cursor,
  Alt-Tab releases the mouse, clicking back captures again.

## Display options: resolution, fullscreen, 60 fps (2026-11-11, opt-in, to confirm live)
All off by default. Set the variables in the shell, then `tools\boot_visible.ps1 -Seconds 600`.
Best with other GPU-heavy programs closed.
- `WRC_FPS=60`: the engine's own 60 fps mode. Check: movement, animations, physics, reload and
  fire rates feel the same speed as at 30; the intro movies and their sound stay in sync;
  cutscenes / scripted scenes end where they should; the HUD timers. The log's `frame rate:`
  lines should read about x1.00.
- `WRC_RES_SCALE=4k` (or `1080p`, `1440p`, a factor 1-8): sharper picture, same layout. Check:
  HUD and text, the colour grading (no black / tinted screens), the scope zoom (focus distance
  sharp, rest soft), monitors / screens in the level, movies, the pause and Home menus.
- `WRC_FULLSCREEN=1`, or F11 / Alt+Enter in the window: borderless fullscreen and back. Check:
  mouse capture still confined, Alt-Tab and back, no black frames or flicker when toggling,
  resizing the window.
- If the picture freezes, is black or shows the old low-resolution frame, send the run's
  game.log (the `presenter:` lines) and try `WRC_PRESENT=gdi` with the same settings.
- When all of it looks right: decide which of these become the defaults.
- Runs so far (vis4k60, vis4k60prof): 4K + 60 + fullscreen showed the picture from the GPU;
  the player was seen jumping without input (it was the test script's A presses, not the
  game); 41-45 fps while firing. Run vis4k60opt after the scaled-copy change: firing 54-58 fps,
  scope zoom ~38-47 fps. Run vis4k60es (early submits, quiet GPU): corridor and firing 60 fps,
  scope zoom 41-56 fps. Run vis4k60z (depth copies on the GPU path): 59.5-60 fps outside the
  scope, zoomed windows 46-49 fps (no extra waits for depth copies any more; the game's own
  draw-done waits remain). Run vis4k60p (wait probe): firing 48-58 fps, zoomed and firing
  37-45 fps, zoom alone 58.7; the firing drop is 3.5-5.7 token waits per frame the game does
  not wait for (docs/PERFORMANCE.md). Open: F11 / Alt+Enter toggling,
  resizing, Alt-Tab, and a verdict on the picture.
