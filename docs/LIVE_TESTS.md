# Live tests

Things only a live (visible) run can check (feel of the aim, picture vs Dolphin, audio sync). Each entry:
what to test, where, which switch, what result means what, status.

## Open

- **Right stick aiming** (2027-01-02, GitHub issue 7, docs/INPUT.md "Direct aim"). A controller, any level. Settings > Controls:
  Stick Turning Speed 180, Stick Response Smooth; compare with the defaults (80, Even). Check: turning, small corrections on a
  distant enemy, the scope, Invert Stick Up and Down. Also target lock (LT) with the centred crosshair. Report: too slow / too
  fast, jerky near the centre, the crosshair leaving the centre. Good: make 180 and Smooth the defaults. Status: open; no
  controller has been tried live. Headless the rates are as set (runs stickdef, sticksm).

- **Quit to Desktop** (2026-12-26, docs/INPUT.md "Quit to Desktop"). `build\release\TheConduit.exe`: Settings > Gameplay > Quit to
  Desktop in Main Menu = On, Play, load a profile, choose the last button of the main menu with the mouse. Check: the game and the
  launcher both close; the button sits well above the logo. Report: the launcher coming back, a button out of place.
  Status: works live by the log (2026-12-26, from the launcher, fullscreen): chosen at 27 s, game and launcher closed in the same
  second. "It looked good": a PC default now.

- **Button pictures, F1 map, launcher** (2026-12-25, docs/PROMPTS.md, docs/LAUNCHER.md). Start
  `build\release\TheConduit.exe`: Settings > Button Pictures = My Controls, then Play. Check: menus show the left
  mouse button and Esc; touching a controller changes them to its buttons; hints in a level (jump, crates, reload)
  show your keys. F1 shows / hides the controls, F2 frees the mouse. E opens an ammo crate while its hint is up. Rebind
  a key on the Controls page: the game, F1 and the hints all follow. Report: a picture that stays the Wii
  Remote's, a wrong one, the panel misplaced or flickering, a key that does nothing.
  Status: **seen live 2026-12-25** (levels 01 and 02, 4K / 60, keyboard, 13.6 minutes): "Looks good"; the pictures are a PC
  default now. The log shows F1 used, E opening a crate, 60 fps. Not seen: a controller (Xbox / PlayStation).

- **Crash after 13.6 minutes in that run: fixed** (docs/STRATS_RCJP8P.md "Heap guard"). Kept bodies filled the
  chapter's strat heap; the oldest ones now go when it gets short. Reproduced and checked headless with a heap filled on
  purpose. To see live: a long stretch of chapter 02 with many kills, no crash; the oldest bodies vanish after about 25.

- **Idle pause menu: passed by the log** (run visidle2, 4K / 60 fullscreen, 2026-12-25): paused for over 11 minutes, 60 -> 20 fps
  after 30 s, 60 again at the first input, play went on 2 s later; the remote stayed connected, 0 audio underruns.
  How the first mouse movement feels was not commented on.

- **One thread per core** (`WRC_ONE_PER_CORE=1`): "Looks and performs well" (run visonecore, 4K / 60 fullscreen, the whole
  memorial fight from 03_16, 2026-12-25). Still opt-in.

- **Player stats after a mission** (2026-12-25, docs/INPUT.md "In menus"): at "Mission Completed" the prompt "1 View Player
  Stats" did nothing (run visonecore); 1 now sends the Nunchuk's Z in menus, as LT / L2 does. To see live:
  finish a mission, press the key the picture shows: the stats page should open, and Continue still work. With a controller,
  LT / L2 the same. Also: the up arrow (no longer 1) is D-pad up in menus. Checked headless: every picture's input against
  what it sends (`--selftest menus`), and key 1 arriving as Z in a running level (run endsend1). **Not** checked: the real
  end screen (not reached headless).

- **Level files in RAM** (2026-12-25; a PC default since live run vispreload1, 03_01: "Good"): still to see,
  a change of chapter: sounds, loading and level changes as before? The log's `disc preload:` lines
  show what was loaded. `WRC_PRELOAD=0` turns it off.

- **Installing the build tools** (2026-12-30, docs/PACKAGING.md "Installing the build tools"): needs a PC (or a virtual machine)
  without Visual Studio and the Vulkan SDK. RecompLauncher: tick both on the setup screen, Set Up: two questions for
  permission, then the build without a stop. The same with "Accept and install" in TheConduit.exe. Also answer No once.

- **Disc images and archives** (2026-12-30, docs/PACKAGING.md "Disc images and archives"). In `TheConduit.exe` of a
  fresh folder: Set Up, "Select disc image or archive", an ISO / WBFS / 7z; without Dolphin in a usual place it should
  ask for DolphinTool.exe and go on once it is chosen. The same in RecompLauncher (new `dolphintool` add-on). Automated:
  every path through setup.ps1 and `--prepare`; the file dialogs and RecompLauncher were not clicked through.

- **RecompLauncher by hand** (2026-12-23, docs/PACKAGING.md "RecompLauncher"). In RecompLauncher, add the
  game from the release zip (or `recomplauncher.json` of a local build), choose the extracted DATA partition,
  press Set Up: the progress bar should move through the six steps and end ready to play; press Set Up again:
  "Already built" at once. Then start it, change a few settings (window mode, 30 fps, reflections on) and
  check they take effect; Saves / Open Logs Folder open `recompdata\user\nand\...` / `recompdata\logs`.
  Also try a wrong folder (it should ask for the folder again). Automated: the setup step in a fresh unpacked
  release (wrong folder, full setup, rerun) and a headless start through TheConduit.exe.

- **Frames in flight** (2026-11-14, opt-in, docs/PERFORMANCE.md "The wait at the frame's XFB
  copy"). `$env:WRC_FRAME_DEFER='1'`, then `tools\boot_visible.ps1` with the usual windowed
  defaults (4K / 60 fullscreen, ray-traced effects) in a place that drops below 60 without it:
  04_01's lobby with the two agents and its mirror floor. Expected: 60 fps there (headless:
  52-53 -> 60 with effects off, 49 -> 59 with AO + bounce + shadows; the scope in 03_01 57 ->
  60), the same picture, no flicker. The log's 5-second renderer line
  ends with `frames in flight: ...` and shows `GPU waits per XFB copy 0.00`. Report: any hang
  (the first version hung a few seconds into a level: the picture froze while the music played
  on), one-frame flicker of the whole picture or of glowing / blurred parts (bloom, the scope's
  blur), a picture that lags the mouse more than before, tearing or a stale frame in a 1x GDI
  window (`WRC_PRESENT=gdi`), anything odd while zoomed with the scope.
  Status: a PC default in windowed runs since 2026-11-14 (after runs visdefer1 and visatcopy1).
  Headless (04_01, 03_01 with and without the scope, 01_01; replays identical to
  the switch off), then **seen live 2026-11-14** (run visdefer1, 04_01, 4K / 60 fullscreen, AO +
  bounce + shadows, reflections off, 194 s, scope used): live verdict "All stable. FPS at
  around 58." The game rendered 58.6-60.0 fps in every 5-second window (median 59.9, none below
  58; the same level without the switch, run visrefl7 with reflections on: 48.7-60.0, median
  58.6, 21 of 54 windows below 58); no "sampled" wait, the frame before never waited for more
  than 0.02 ms per frame. The 58 on screen is the presenter: it showed 55.2-58.0 frames per
  second (median 57.4) of those rendered, as in runs without the switch (livebodies3: median
  57.4 of 59.8 rendered). That gap is the presenter's own and is open. Still opt-in: whether it
  becomes a default was decided after visatcopy1. Not seen: a 1x GDI window, other levels, a fight.

- **VI retrace at its real rate** (2026-11-14, default; `WRC_VI_STEADY=0` = as before;
  docs/PERFORMANCE.md "Frames that never reach the screen"). The emulated retrace ran at 59.0
  Hz instead of 59.94, so the screen got at most 59 of 60 frames (57.4 in the runs). Any
  windowed run at 60 fps. Expected: an on-screen frame counter closer to 60 than the 58 of run
  visdefer1; movies in sync, music and speech at their usual speed, nothing faster or slower.
  The log's `presenter:` lines now end with `... retraces, ... copies published, ... never
  shown, ... wake-ups without a new copy, ... ms per present`: send them back, they say where
  the remaining frames go. Report: judder that was not there, sound out of step with a movie.
  Status: headless (retrace 59.94 per second, game clock x1.00, audio unchanged), then live
  run visvi1 (04_01, 4K / 60 fullscreen, frames in flight): retraces 60 per second, frames shown
  median 59.0 per second (57.4 before), game clock x1.00; no verdict given yet on the feel.
  Next: `$env:WRC_PRESENT_AT_COPY='1'` in the same run (shows each frame when it is made, the
  display runs at 239 Hz); expected: shown frames equal to rendered, the counter at 60.
  Report: judder, frames out of order (a jerk back), movies or menus that look wrong.
  Live run visatcopy1 (with it): every frame made was shown (0 never shown), shown frames
  median 59.8 per second for 59.8 rendered. **Verdict: "Smooth, keep it"**: frames in
  flight and presenting at the copy are PC defaults in windowed runs since 2026-11-14
  (`WRC_FRAME_DEFER=0` / `WRC_PRESENT_AT_COPY=0` off, setup `-PcOff frames,present`).
  Movies with both on (run visrefl8, another session, 2ede80e): the logos and LevelIntro04.bik
  (24-95 s) played to the end with sound, briefing pages advancing; the presenter showed every
  frame (299-300 per 5 s, 0 never shown) and none from guest memory: the game's Bink frames are
  drawn by the GPU and copied to the XFB like any other frame, so the guest-memory path was not
  used. Still open: the 1x GDI window, other levels.

- **Dead enemies stay** (2026-11-14, opt-in, docs/STRATS_RCJP8P.md). `$env:WRC_KEEP_BODIES='1'`,
  then `tools\boot_visible.ps1` and play a fight (02_01's airport has Hybrid soldiers early).
  Expected: a killed enemy falls and stays as it fell, with its normal skin and shadow; no dust
  puff, no "decay" sound, no dissolving after ~4 s; bodies do not block you or bullets; they are
  gone after the next level load. Log: `bodies: kept ...`. Report: an enemy type that still
  dissolves (name it and the level), bodies that flicker, stand back up, slide, or float, a fight
  or door that no longer opens after clearing the room, frame rate in a room full of bodies.
  Status: live run livebodies1 (2026-11-14): Hybrid_Suit bodies stuck in the dissolve, looping (the
  suit material goes to `death_decomposeB`, which was not matched); fixed, to be checked again live.
  Live run livebodies2: no dissolve, but suit bodies blinked out for ~2 s of every ~4 s (the death
  script fades their alpha); fixed (alpha writes refused for kept bodies), to be checked again live.
  F12 captures work again (seven written in livebodies2).
  **Seen live 2026-11-14** (run livebodies3, 02_01, 4K / 60 fullscreen, three Hybrid_Suit kills): live
  verdict "looked right"; 53-60 fps, no errors. Made a PC default the same day.
  Still open: other enemy families (later levels) and the bodies going away at a level load.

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
  starts fullscreen at the monitor's resolution, 60 fps; ray tracing
  is off since 2026-12-24 (log line `PC defaults (WRC_PC_DEFAULTS=0 off): ...`). Check it looks like the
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

- **Ray-traced reflections** (2026-11-14, opt-in, branch `rt-reflections`). `$env:WRC_RT_REFL='1'`
  (with or without the other RT switches). Best place: level 02_01 (`$env:WRC_OVERLAY` =
  `userdata/overlay/level02_01`), the airport hall: the polished floor should reflect the lit
  billboard, the ceiling lights and the counters. Also 05_01 (desk fronts), 03_01 / 01_01 (painted
  walls and floors at flat angles, metal props). **F9** switches the reflections off / on; **F5**
  steps through the debug views (material classes: grey matte, green painted, blue floor, yellow
  metal, red emissive; the scene by primary rays; reflections alone; off). Expected: reflections
  that follow the camera, blurrier on rougher surfaces, nothing on plain concrete walls. Known:
  only what is on screen or in view can be reflected (edges where it ends), sharp reflections are
  soft at 4K, a fixed fine pattern on rough reflections. Report: surfaces that are too shiny or too
  dull (with the F5 class view they can be named for the table), wrong colours or brightness in a
  reflection, flicker, frame rate. Status: run visrefl1 (2026-11-14, 4K / 60 fullscreen, all four
  effects): "many textures are smudged" (the reflection was laid over the textures; now only
  what is brighter than the surface is added, checked on that run's two captures at 4K). F9 / F5
  not pressed; 46-60 fps in gameplay, 16-24 fps in the level's first ten seconds (not reproduced
  headless). Run visrefl2 (the new blend): the floor there is carpet and reflected; bags and
  suitcases smudgy; NPCs' clothes smudged and reflective. Now: nothing is taken for metal or a
  glossy floor without a table entry, grainy textures (carpet, fabric) and characters / props do
  not reflect, reflections are traced at full resolution and sharp. Little reflects until the
  table is filled per level. F5's first view shows what does (grey = matte). Run visrefl3: the
  metal detector mirrored the skybox at some angles (rays towards walls that were not drawn that
  frame ended on the sky dome): the sky now gives nothing off screen; reflections traced at 3x the
  EFB after 35-38 fps at the gate. **Stage 2** since: level geometry is kept once seen, so the
  gate and other mirrors should show the hall behind you too after you have looked around; F5's
  fourth view colours reflections by where the ray ended (green drawn this frame, blue kept, red
  nothing). **Seen live 2026-11-14** (run visrefl4, 4K / 60 fullscreen, all four effects): the gate's
  reflections "looked good"; no complaint about carpet, bags, suits or sky; 40-60 fps with another
  project's run sharing the GPU. Stays opt-in. **Table filled, first round** (93 entries from 43 start
  points): polished floors and marble in 04_01 (the Library's lobby), 05_03, 06_05; metal doors,
  shutters, ducts, chrome and brass, cars in 07_01. Checked on 4K replays only, to see live: best
  04_01 and 06_05. Report surfaces that reflect and should not, or the other way round (F5's
  first view shows the class). Open: the sub-levels not surveyed, glass.
  Run visrefl5 (04_01, 4K / 60 fullscreen, all four): white suits and no direct aim (both fixed
  on main, merged into the branch), and "the reflections on the floor are distorted": a pale
  patch across the corridor floor, from floor normals bent for the game's gloss; floors are
  mirrored about the world's up now (docs/GX_RCJP8P.md). **To see again live in 04_01**: the
  corridor and lobby floors (clean mirror of doors, columns, vault, bodies; no patches), the
  suits black, the aim. Also worth a look: the train in 01_04 (its cab's metal trim beside the
  lit advertisement).
  **Seen live 2026-11-14** (run visrefl6, 04_01, 4K / 60 fullscreen, all four, merged build):
  "looks better, but performance is really down; the house walls should not be reflective,
  they are stone walls". Since then stone reflects only as a floor and nothing reflects without
  a table entry. **To see again**: no wall mirrors in 04_01; F5's first view shows what reflects
  (blue floors, green varnished wood, yellow metal, grey everything else). Frame rate: judge it
  with no other game running (two were on the GPU around that run), F9 toggles the reflections
  for a comparison in place. **Seen live 2026-11-14** (run visrefl7, 04_01, same settings, GPU
  free of other games): "looked good", walls and frame rate (median 58.6 fps, lowest 5 s 48.7).
  Again after the merge with frames in flight on (run visrefl9, 2026-11-15, 270 s of play,
  through a reading room's bookcases too): "looked good", median 59.8 fps; dips only in the pause
  menu and one firefight among the bookcases (46-52). Pad scripts for 04_01 must press A until
  about 43 s: a slow boot otherwise leaves the level's intro movie waiting on Continue.
  Stays opt-in. Open: the train in 01_04, the sub-levels not surveyed, glass.

- **Mouse cursor hidden over the game** (2026-11-12). The Windows cursor is not drawn over the
  focused game window (gameplay and menus; the game draws its own pointer); F2 shows it until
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

- **Aiming while zoomed + game thread speed-up** (2026-12-24, docs/INPUT.md "Zoom", docs/PERFORMANCE.md last
  section). 04_01, 4K fullscreen with sound, ray tracing off. Run visgamethread (60 fps, 300 s): median 59.9 fps,
  lowest 5 s 57.2, one audio underrun (about 4:25-4:30, cause not known). Run visfps30 (`WRC_FPS=30`, 202 s): 29.9-30.0,
  no underruns. No hang or error in either log. **Verdict 2026-12-24, zoomed aiming at 30 against 60 fps: "Same, both
  good".** Not reported separately: controller stick, every weapon that zooms.
- **Bump and gloss on characters, world and weapons** (2026-11-14, always on, docs/GX_RCJP8P.md
  "Bump stages and add previous"). Any visible run; 04_01 (`userdata\overlay\level04_01`) for the
  suit enemies. Expected: the agents' suits are black with a thin light rim instead of grey-white;
  weapons show their shape and a soft reflection of the surroundings instead of flat black; walls
  and floors show some relief. Report: a surface that glitters, flickers or swims when the camera
  turns, anything too bright or too shiny compared with the console / Dolphin, and whether the
  whole picture now looks too bright in 02_01.
  Run vissuits1 (2026-11-14, 04_01, 4K / 60 fullscreen with the ray-traced effects on, 57-60 fps,
  106 s: the opening cutscene with the two agents, then a fight): suits black in the cutscene and
  in combat. **Verdict 2026-11-14: "All good, suits look right."** Not compared against the
  console / Dolphin, and 02_01 (a little brighter overall since this change) was not looked at.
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

## Textures released when unused (2026-12-28)

- A long session (over 30 minutes, several levels, some deaths and reloads) with the default settings. Check: no white, black or
  wrongly lit surfaces, no hitch when walking back into an earlier area. The log's `kept:` part should stay near 2,048 descriptors
  or below and count released textures; `out of texture descriptors` must not appear.
