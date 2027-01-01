# Input (runtime/input/)

The game's own Bluetooth / WPAD / KPAD stack talks to a virtual Wii Remote + Nunchuk
(runtime/ios/bluetooth.cpp, runtime/input/wiimote.cpp). runtime/input/input.cpp fills the
remote's state at 100 Hz from the PC devices. Headless runs read only the pad script, never the
player's keyboard, mouse or pad.

## Bindings (2026-11-10; one table since 2026-12-25)

The table is `runtime/input/bindings.cpp`: it feeds the input layer, the F1 controls map and the button pictures
(docs/PROMPTS.md). The launcher's Controls page changes it, or `WRC_KEYS="crouch=C,melee=V|Mouse4"` /
`WRC_PAD="crouch=RS"` (`|`: two inputs, `none`: unbound). PlayStation controllers (DualShock 4, DualSense) are read
over HID (`runtime/input/pads.cpp`), others over XInput; the device used last decides pictures and F1's page.

Game actions are the game's own default layout (Options > Control Options > Controller Layout,
preset "Ford"): D-pad up Spin, right Next weapon, down Zoom, left Next grenade; A Jump (and
"Press A to ..." use prompts); B Shoot; Minus Reload / Pickup; Plus ASE; 1 Score (multiplayer
only); 2 Pause; Nunchuk C Crouch, Z Target lock; shake Wii Remote = Melee, shake Nunchuk =
Throw grenade. Home is not mapped.

| Action (Wii button)          | Keyboard / mouse                  | Xbox pad            |
|------------------------------|-----------------------------------|---------------------|
| Move (Nunchuk stick)         | W A S D                           | left stick          |
| Aim / turn (pointer)         | mouse                             | right stick         |
| Shoot (B)                    | left mouse (gameplay)             | right trigger       |
| Jump / confirm (A)           | Space, Enter; left mouse in menus | A                   |
| Target lock (Z); player stats after a mission | 1 | left trigger        |
| Crouch (C)                   | Ctrl                              | B (gameplay); Y in menus |
| Reload / pickup (Minus)      | R; E away from use prompts        | X                   |
| Interact / ammo crates (A at a "<JUMP> to ..." prompt) | E, Enter, Space | A |
| ASE (Plus)                   | Shift                             | right stick click   |
| Score (1, multiplayer only)  | Tab                               | Back / Select       |
| Pause (2)                    | Esc (gameplay); P in menus        | Start               |
| Back in menus (B)            | Esc, right mouse                  | B                   |
| Spin 180 (D-pad up)          | Alt (gameplay), arrow up          | d-pad up            |
| Next weapon (D-pad right)    | Q (gameplay), 2, arrow right      | d-pad right         |
| Zoom / scope (D-pad down)    | right mouse (gameplay), 3, arrow down | d-pad down      |
| Next grenade (D-pad left)    | 4, arrow left                     | d-pad left          |
| Melee (shake Wii Remote)     | middle mouse                      | left bumper         |
| Throw grenade (shake Nunchuk, one throw per press) | G           | right bumper        |

Gameplay keys changed on 2026-11-11: E interact / ammo crates (see "E" below), Q next weapon,
Alt spin 180, right mouse scope, 1 target lock (was right mouse). Alt alone and F10 no longer
open the window menu (launcher/window.cpp); Alt+F4 still closes. Menus keep left mouse = A,
right mouse = B.

**In menus** (`menu_binding` in bindings.cpp, 2026-12-25) the menus' own inputs come first: left mouse / Enter / Space and pad
A = A, right mouse / Esc and pad B = B, Backspace and pad X = Minus, arrows and the d-pad = D-pad. The other buttons (Z, C, 1,
2, +, stick, shakes) stay on their action's binding. If that binding is one of the menus' own inputs, or unbound, the
action gets another input there: its default if free, else a free one (Pause: P; Crouch on a pad: Y). 2, 3 and 4 are also D-pad
right, down and left unless an action above has the key. Until 2026-12-25 1 was D-pad up in menus and nothing
sent Z there, so "1 View Player Stats" on the Mission Completed screen did nothing (live run visonecore), nor did
the left trigger; the pictures for 2 (Esc) and C (pad B) were wrong in menus too. D-pad up is the up arrow.
Check: `conduit --headless --selftest menus` presses the input each picture names, for keyboard, Xbox and PlayStation, with
the defaults and five sets of changed bindings, and compares what the remote would send.

Menu / gameplay mode comes from the game (title symbols, found by memory diffs, runs pflag /
pflag2 / modechk): `GameLevelLoaded` 0x80624A90 (word) is 0 in the front-end and non-zero from
the moment a level starts loading, through streaming into the next part; `GamePausedFlag`
0x80624A64 (byte) is 1 while the pause menu is up. Gameplay = (level word set, or the player
strat read the pointer in the last second) and not paused. The player strat calls the strat
native `ass_WiiGetPointerPos` once per frame while it is in control, in every level; the level
word alone is 0 during all of 04_01's gameplay (run mode0401), which left 04_01 in menu bindings
without direct aim (visible run visrefl5, 2026-11-14; fixed and checked in 04_01 and
03_01, runs modefix04_01 / modefix03_01). After 3 s unpaused without a pointer read (front-end,
level end, death, long cutscene) the next player starts with a level view and no use prompt.
(The first version used a byte of 0x8074CF94, which is part of a 32-bit value, not a flag: it
flipped when 01_02 streamed in and left the menu bindings on, live run liveaim.) The meaning
of Esc and pad B is fixed when the key goes down (pausing flips the mode while Esc is held).
Headless runs log the mode too (`input: gameplay mode` / `menu mode`).

## After a long pause: the remote went to sleep (2026-12-25)

Left in the pause menu for some minutes, the game took no input any more (live run visspec1). WPAD saves a
real remote's batteries: when its data has not changed for `WPADAutoSleepMinutes` (byte 0x807513F6, set
to 5 by WPADInit, 0 = never), 0x8019BCA0 disconnects it. A keyboard and mouse at rest send exactly the same
report every time. Run idletrace: last button at 42.4 s, HCI Disconnect at 343.4 s with 0x8019BDEC in its
call chain, script presses at 365-371 s never seen. The PC devices were polled by the remote's own tick,
so without a remote nothing could wake it.

runtime/ios/bluetooth.cpp now sets the time to 0 when the remote connects (only if it reads 5), and after
any disconnect by the host keeps polling the devices: a button press pages the host again, as on a
real remote. `WRC_REMOTE_SLEEP=<minutes>` (dev) sets another time, to check the reconnection.
Headless: idlelong, 310 s paused without input, no disconnect, the menu then took every press; idlereconn (1 minute):
disconnected at 103.5 s, the press at 115.3 s reconnected the remote and closed the menu 0.4 s later.

## E: interact and ammo crates (2026-11-11, fixed 2026-12-25, to confirm at a real crate)

The Wii game asks for A at ammo crates ("<JUMP> to get Human ammunition", gametext
Platform-Wii-53) and other use spots ("<JUMP> to interact", Platform-Wii-52); A is also jump, so
E cannot simply be A. Goal: E presses **A while such a prompt is up**, otherwise Minus (reload /
pickup). The meaning is fixed when E goes down. Live test 2026-11-11: crates still open only with
Enter.

- Player and crate scripts read buttons inside the strat VM (the player calls no controller native
  in gameplay), so a crate press and a jump look the same to the input layer; the HUD shows the
  prompt. Live runs ekey-live / ekey-live2 / ekey-live3 (`WRC_NATIVE_TRACE=1`, crate in the
  level picked for it) show it: the HUD strat calls the strat native `ass_FlashMovieCallY`
  (0x8007D0E4, table entry 0x8055ECD8) with `"vShowInstructionText", <Platform-Wii-53 entry>` when
  the player reaches the crate and `ass_FlashMovieCall` (0x8007D2F0, 0x8055EBE0)
  `"vHideInstructionText"` when he leaves. (Pickup / health messages go through
  `vAddMessageToQueue` / `vClearMessageFromQueue` instead, `ass_FlashMovieCallYI` / `CallI`; a
  first version hooked those, wrongly.)
- runtime/input/input.cpp wraps both natives at start (bytes and table entries checked; on a
  mismatch an error is logged and E stays Minus) and calls the originals via
  `generated_function()`. **Why E stayed Minus until 2026-12-25:** the hook compared the wrong words. The Flash
  function's name comes with its path (`_level0.HUD_Common.vShowInstructionText`), and the text argument is an entry
  whose first word points to the id. Now the last part of the name counts and the id is read through the entry.
  Run ingame-keyboard (03_02, the crate's text shown by `WRC_DEV_INSTRUCTION`): `use prompt Platform-Wii-53 up: E = A`,
  and gone when another text replaces it.
- Pad scripts: button `e` behaves like the E key. Headless run ekey2: `e` sends Minus, no jump.

`WRC_NATIVE_TRACE=1` (dev): wraps every strat native (native table 0x8055DC28..0x805624F0, about
2250 natives), logs each (native, strat) pair the first time it is called in gameplay and again
after 1 s without calls (`nattrace:`), and every change of the arguments of the Flash HUD natives
with the strings they point to (`flashtrace:`).

`WRC_NATIVE_TRACE=3`: the same in menus too.

## Quit to Desktop (`WRC_QUIT_MENU`, a PC default in windowed runs since 2026-12-26, `=0` off)

A button of our own at the end of the game's main menu, with its help text, in the game's five languages; choosing it ends
the program (`runtime/os/quit_menu.cpp`). The launcher has a setting for it (Gameplay).

- **The menu:** the script `TitleMenu` calls `ass_FlashMovieCallYB(movie, "vAddButton", <text entry>, 1)` per button (5 with
  Extras), then `ass_FlashMovieSetVarY(movie, "m_szTitle", <UI-MainMenu-1>)`. There one more `vAddButton` goes in; the
  movie does the rest (place, highlight, pointer).
- **The answer:** the movie calls `ExternalInterface` (engine callback 0x800F23F8: view r4, name r5, values r6, count r7):
  `on_gain_focus(index)`, `PlaySound(name)`, `selection_made(index)`. The script does not know our index, so
  `selection_made` never reaches it, and `on_gain_focus` reaches it as another button's, whose help text is replaced.
- **The end:** as closing the window, but only once no save file has been open for writing for half a second. The exit code is 0, or
  `WRC_QUIT_CODE`: the launcher's menu sets 10 and then closes too instead of coming back.
- Checked headless (runs quitmenu4-7): place, help text, wrapping past both ends, chosen with the pointer, exit code; without the
  switch the menu is unchanged. Seen live from the launcher ("looked good"): both closed. Only seen in English.

## Mouse look (default on since 2026-11-10; `WRC_MOUSELOOK=0` turns it off)

- The mouse is captured in gameplay and free in menus (see above). F2 releases / captures by
  hand (F1 until 2026-12-25; F1 now shows the controls); switching windows releases it, and moving or clicking in gameplay captures it again.
- While captured: mouse motion turns the view (left = shoot, right = target lock).
- How: raw mouse motion (WM_INPUT) and the right stick set the Wii pointer's offset from the
  screen centre (mouse: in proportion to its speed, smoothed over ~3 polls at 100 Hz). The game
  turns while the pointer is outside its bounding box, so the view follows and stops with them.
  Lowering the bounding box in the game's control options feels closer to PC mouse look.
- `WRC_MOUSE_SENS=<factor>` (default 1.0) scales the mouse offset.
- Any movement starts just outside the game's dead zone, so the camera turns at once and the
  crosshair stays near the centre. **Set Options > Control Options > Wii Remote Dead Zone to its
  minimum (32 x 22)** once (saved in the profile); `WRC_AIM_DEADZONE` (default 0.03 of the
  picture width) is the offset the input layer starts at. Default dead zone is 224 x 246.
- Menus: mouse and right stick move one shared cursor; the mouse takes over only when it moves
  (the stick's cursor used to snap back to the mouse position).
- Focus loss parks the pointer at the centre (it used to stay where the mouse left it, and the
  game kept turning or kept a menu item selected).
- With direct aim (below, the default since 2026-11-11) the pointer model above is used only
  with `WRC_DIRECT_AIM=0`.

## Direct aim (default on since 2026-11-11; `WRC_DIRECT_AIM=0` turns it off)

PC shooter aiming: the crosshair stays in the centre and the mouse turns the view directly
(yaw and pitch from the mouse counts, no dead zone, no turn speed). Menus are unchanged.
Live run directaim-live (2026-11-10/11, 10 minutes in 03_01): "feels right", so it is the
default for runs with real input devices. Headless runs keep the pointer model unless
`WRC_DIRECT_AIM=1` (pad scripts that turn with `px` / `py` keep working).

- `WRC_MOUSE_SENS=<factor>` scales it; the base is `WRC_AIM_DEG` = 0.04 degrees per mouse count
  (about Source sensitivity 1.8). `WRC_AIM_MAX_PITCH` (default 75) limits looking up / down.
- **Right stick** (`stick_turn`): `WRC_STICK_SPEED` degrees/s sideways at full tilt (default 80), 0.6 of that up and
  down; `WRC_MOUSE_SENS` no longer changes it. `WRC_STICK_CURVE=1` (Smooth): a round dead zone, then the square of the tilt,
  from 0; the default (Even) starts at a quarter of the speed when the stick leaves its dead zone. `WRC_STICK_INVERT=1`.
  The defaults turn as before until a controller has been tried live (docs/LIVE_TESTS.md). Scaled with the zoom like the mouse.
- **Zoom** (2026-12-24, player report "zoom aiming is too fast"): the turn per count (mouse and
  stick) is scaled by tan(fov / 2) against the unzoomed view, so a mouse move covers the same
  distance on the screen at every zoom. The view angle is a float in the camera object (+ 0x11C,
  vertical, radians; `ass_SetFOV` / `ass_GetFOV`): 0.9204 unzoomed (600 engine units), 0.2045
  through the scope in 03_01, where the picture used to move 4.8 times as fast. The frame rate
  had no part in it (turns are per count). `WRC_AIM_ZOOM_SCALE=0`: as before.
- How the game aims (found with a native-call trace and MEM1 diffs, runs aimtrace / aimdump /
  aimpitch2): the player is a strat (script object) running the engine's own script VM. Once per
  frame it calls the strat native `ass_WiiGetPointerPos` (0x800FB478, native table entry
  0x80562050), works out its aim from the pointer, then calls `ass_ForceCameraUpdate`
  (0x800826F8), draws the crosshair panel at the pointer and raycasts the shot.
  - Body yaw: float at strat + 0x244, 4096 per turn; it grows while the pointer is outside the
    dead zone (Turning Speed). This is the only accumulated angle.
  - Aim angles: the player's camera strat (pointer at player + 0x268) holds them as its own
    angles, + 0x240 pitch and + 0x244 yaw (previous-frame copies + 0x2F0 / + 0x320), = body yaw
    plus the pointer's offset in the view. The game has no pitch of its own: it is recomputed
    from the pointer every frame, so the view tilts back when the pointer returns to the centre.
  - Fixed 2026-11-11 (live test: "the mouse no longer aims vertically", run livekeys, level select
    into 03_02): the first version wrote pitch to player + 0x8B0, which is the camera strat only
    when the heap puts it right after the player (starting in 03_01). Starting in 03_02 the
    camera is elsewhere and the write hit an unused player field. Found with MEM1 + MEM2 dumps
    (`WRC_MEMDUMP_MEM2=1`, run layout0302b); checked in both start levels (runs pitchfix03_02,
    pitchfix03_01). Overlay `userdata/overlay/level03_02` starts in 03_02.
- What the runtime does (runtime/input/input.cpp, `hle::ass_WiiGetPointerPos`,
  `hle::ass_ForceCameraUpdate`, title addresses in tools/recomp/config/RCJP8P/symbols.txt): both
  natives are replaced by native versions that do what the originals do (their bytes are checked
  first; on a mismatch direct aim stays off). With direct aim in gameplay, the pointer native
  returns the centre to the strat that asks (crosshair centred, aim = body), adds the mouse
  counts since the last frame to that strat's body yaw, and keeps its own pitch, which it writes
  into the camera strat's pitch before the script runs and again in the camera native (after the script
  recomputed it, before the camera and the shot read it).
- Mouse counts are taken once per game frame, straight from the window's raw input at that
  moment, and the right stick turns by its rate times the frame's real duration. (Until
  2026-11-14 they went through the 10 ms input poll: at 60 fps a frame got one or two polls' worth
  of motion, the turn speed alternated, and the weapon's sway trembled while turning (seen in a
  recording). Run smoothaim: per-frame turn = 300.0 counts/s, spread 0.2, where the poll path gave
  3 / 6 / 9 / 12 counts per frame. Pad script `mx` / `my` are now a steady rate like a mouse.
  `WRC_AIM_LOG=1` logs each frame's turn and view angle. Live check: smooth, visible run livesmooth in 04_01,
  fullscreen, 60 fps.) Counts no strat takes for 0.2 s (cutscene, death)
  are dropped. Pitch is kept across pause and reset to level when a new player strat appears
  (level start, respawn) or the game returns to the front-end.
- Checked headless (runs directaim1-3, scripted `mx` / `my` motion): turn left / right with yaw
  wrap, look up 35.6 degrees and down 31.6 degrees, pitch kept through pause / resume, clamp at
  the limit, crosshair at (320, 224) in every shot; without `WRC_DIRECT_AIM` the pointer turning
  is the same as before (run defaultaim). Not yet checked: shots hitting the crosshair at a
  steep pitch, target lock (Z),
  vehicles / turrets if the game has strats that read the pointer differently.

## Pad script (headless / automated runs)

`WRC_PAD_SCRIPT="95:a,100:a,110-112:sy=1,120-121:px=0.3"`: comma-separated items, seconds
since input start (wall clock):
- `T:btn` press for 0.15 s, `T1-T2:btn` hold. Buttons: `a b 1 2 plus minus home up down left
  right c z shake ncshake`, and `e` (the E key: A at a use prompt, else minus).
- `T:key=1` / `T:pad=LT` a key, mouse button or controller button by its name in the bindings table, sent through the
  bindings in force (the way a player's input goes; `a`, `z`, ... above are the remote's buttons).
- `T1-T2:sx=v` / `sy=v` Nunchuk stick (-1..1), `px=v` / `py=v` pointer (0..1).
- `T1-T2:mx=v` / `my=v` mouse motion in counts per 10 ms poll (direct aim tests).
- `T1-T2:rx=v` / `ry=v` the controller's right stick as read (-1..1, up and right positive; direct aim, headless).

Pointer positions in the script and from the mouse are **screen** positions (0..1 of the
picture). The input layer inverts how the game turns the remote's IR view into its cursor,
measured on the name keyboard (runs ptr2 / ptr3): cursor = 210 + (p - 0.5) * 1450 px in x and
191 + (p - 0.5) * 775 px in y on the 640 x 448 picture. Off-camera sensor-bar dots are reported
as not seen (no cursor). Values far outside 0..1 (e.g. `px=5`) point away from the screen.

Boot timeline (full speed since the renderer readback fix): Nunchuk notice waits for A at
~10 s, Profile Select ~25 s, name keyboard ~35 s with A presses every 3 s from 10 s.
