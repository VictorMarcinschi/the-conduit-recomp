# The launcher: `TheConduit.exe` (`frontend/`)

A menu drawn with Vulkan, for mouse, keyboard or controller. The design comes from the Shattered Memories recomp. It
holds no game code: it writes `settings.ini` and starts `build\release\conduit.exe`.

- **Play** (Set Up while the game is not built). When the game ends with an error, the menu shows the reason
  from its log.
- **Settings:** the table in `runtime/core/settings.cpp`, shared with the game: display, ray tracing, gameplay,
  controls, sound, advanced. Keep `recomplauncher.json` in step with it.
- **Controls:** every action's keys and buttons (`runtime/input/bindings.cpp`), rebindable. A key taken from another
  action is reported.
- **Set Up:** runs `tools\installer\setup.ps1 -Launcher` on the chosen disc image, archive or extracted folder,
  with progress. When `gamedata\extracted` already holds the game, it only builds. After a stop every choice is offered
  again, and "Download Dolphin" / "Select DolphinTool.exe" when that was missing (docs/PACKAGING.md "Disc images and archives").
  Missing build tools: a page that names them and their licences, with "Accept and install" (docs/PACKAGING.md
  "Installing the build tools").
  It says "ready" only when Play will appear: `conduit.exe` and the game files are both there, else it names what is
  missing (`not_ready_reason`). The game files are looked for where setup.ps1's `Find-GameRoot` accepts them:
  `gamedata\extracted`, its `DATA`, or any one folder below it (keep the two in step).
- **Bad places** (`place_problem`): below the temporary folder (an archive program runs the .exe there and deletes it all
  afterwards) the menu and Set Up say so in red, but everything still works; the .exe without `tools\installer\setup.ps1`
  (Explorer unpacks only the .exe) says to unpack the whole ZIP, and Set Up stops with that.

## settings.ini

`<user>\settings.ini` (`userdata\` by default) holds only what differs from the defaults. The **game** reads it when it
starts with a window and turns it into the `WRC_*` variables, before the PC defaults. A variable that is already set
wins, so `--set=`, play.cmd and a shell keep working. Headless runs ignore the file, and without it nothing
changes. **Wii Mode** passes `WRC_PC_DEFAULTS=0` and leaves out the picture and gameplay settings; controls and sound
stay. Bindings become `WRC_KEYS` / `WRC_PAD`.

## Command line

| | |
|---|---|
| (nothing) | the menu |
| `--play`, `--set=WRC_X=v`, or any option of the game | straight into the game; its exit code. 3: not built yet, 4: could not be started |
| `--prepare [--game=PATH] [--dolphintool=EXE] [--install=TOOL --accept-license=TOOL]... [--jobs=N]` | the set-up without a window (RecompLauncher) |
| `--preview DIR [--size WxH]` | every page as PNG, offscreen |
| `--user DIR` | another user folder |

With `RECOMPLAUNCHER` or `RECOMPLAUNCHER_DATA` set it goes straight into the game: RecompLauncher has menus of its own.
The user folder is then `<data>\user` and the logs go to `<data>\logs`.

## Building

Part of the main build (target `wrc_frontend`), and on its own from `frontend/` for the package
(`make_package.ps1`). Static C runtime; `vulkan-1.dll` is loaded late, so `--prepare` runs without a graphics driver.

Checks: `--preview`, and `conduit --headless --selftest settings` (file, variables, defaults, Wii Mode).
