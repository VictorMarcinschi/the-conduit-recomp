# Packaging, installation wizard and uninstaller (The Conduit, RCJP8P)

From the user's own disc image or extracted disc to a playing game on a Windows PC, with nothing from the disc in the package
(2026-11-12). The design follows an earlier wizard / engine / package script
and its install record, Settings > Apps entry and uninstall wizard, adapted to this project.

## Files

| file | what |
|---|---|
| `recomplauncher.json` | RecompLauncher's description of the game: input, setup step, start, settings, saves (section below) |
| `TheConduit.exe` (package only) | `frontend/`: the launcher (docs/LAUNCHER.md), the setup step (`--prepare`) and the program players start; built by make_package |
| `setup.exe` (`-WithWizard` only) | the installation and uninstall wizard (`tools/wizard`; not in releases, not in git) |
| `setup.cmd` | the console alternative: starts `tools\installer\setup.ps1` (arguments passed on) |
| `tools/installer/setup.ps1` | the setup's 6 steps, each idempotent; with `-Wizard` the wizard's non-interactive engine, with `-Launcher` RecompLauncher's setup step |
| `tools/installer/gamefiles.ps1` | step 3's part for disc images and archives, dot-sourced by setup.ps1 (section "Disc images and archives") |
| `tools/installer/buildtools.ps1` | downloads and installs missing build tools, dot-sourced by setup.ps1 (section "Installing the build tools") |
| `tools/installer/uninstall.ps1` | the uninstall engine (install record and link-safe walker) |
| `tools/installer/make_package.ps1` | `package\The Conduit\` + `package\TheConduitRecomp-<version>-Windows-x64.zip` from `git archive HEAD`, refusal list, `TheConduit.exe` |
| `tools/installer/INSTALL.txt` | the user's guide; moved to the package's top by make_package |
| `tools/wizard/` | `wizard.cpp`, `wizard.rc`, `resource.h`, `setup.manifest` (comctl32 v6, per-monitor DPI v2, asInvoker), `CMakeLists.txt` (standalone project, target `conduit-setup`) |
| `tools/recomp/config/RCJP8P/extract_sha1.txt`, `RCJE8P/extract_sha1.txt` | what the user's files must be (357 files: SHA-1, size, path; hashes only). Already committed for `tools/disc/verify_extract.py` |

## The setup's steps (`setup.ps1`)

1. **Computer check:** Windows 64-bit, AVX2 (`IsProcessorFeaturePresent(40)`; FMA3 comes with every AVX2 CPU),
   memory (sets the parallel compiles, `-Jobs`: min(threads, GB / 4)), the GPUs, `vulkan-1.dll`, free disk space
   (asks before going on when short; ~6 GB for a fresh install with a copy of the game files).
2. **Visual Studio, Vulkan SDK, recompiler:** vswhere (C++ tools, clang-cl, CMake + Ninja inside VS), the Vulkan
   SDK (`VULKAN_SDK` of the process, the user or the machine, with `Include\vulkan\vulkan.h`,
   `Lib\vulkan-1.lib`, `Bin\glslangValidator.exe`), then `tools\build.ps1 -Config Release -Target wrc_recomp`.
   Without the SDK CMake would build the game *without* its renderer (`find_package(Vulkan)` is QUIET), so the
   engine stops here instead, and checks `build\release\shaders\gx_uber_vert.h` after step 5 as well.
3. **Game files:** the folder that holds `sys\main.dol` (the folder given, `DATA\` below it, or any one folder
   below it), `sys\boot.bin` must start with `RCJP8P`, or `RCJE8P` (USA, with its
   own hash list: docs/USA_RCJE8P.md). `-GameFolder` copies `sys\` and `files\` into
   `gamedata\extracted\DATA` (only the 357 listed files, resumable: files of the right size are skipped, except `sys\`; not the
   partition's ticket / TMD / certs); `-GameFolder -InPlace` reads them where they are; no argument uses
   `gamedata\extracted`. Then every file's size and SHA-1 against `extract_sha1.txt` (main.dol's SHA-1
   `3f6d1553...` among them; ~2.4 GB, progress in bytes). A stamp (`gamedata\setup_verified.txt`: folder, count,
   bytes, newest write time) skips the hashing on a rerun when nothing changed.
   `-GameFolder` (or `-Game`) also takes a disc image or an archive: next section.
4. **Recompile:** `wrc_recomp generate <main.dol> analysis.txt hle.txt generated`; skipped when
   `generated\wrc_setup_stamp.txt` holds the same SHA-256 of main.dol, the two config files and the recompiler.
5. **Build:** `tools\build.ps1 -Config Release -Jobs n -Target conduit` (Ninja's `[n/N]` become the progress bar;
   the build script itself runs below normal priority). The guest code is optimised with a recording of play
   (`-Tuned on`, `tools\recomp\config\RCJP8P\guest.profdata`: function addresses, hashes and counts, no game code or data;
   docs/PERFORMANCE.md "Guest code tuned from recorded play"). Two fallbacks to the normal build: CMake tries the
   recording on an empty file first and leaves it out when this compiler cannot read it ("Guest code: not tuned, ...");
   when the tuned build itself fails, the setup builds once more without it. `setup.cmd -NoTuned` never uses it.
6. **Finishing:** the user folder (`--user`, default `userdata`), `play.cmd`, the shortcut icon, the shortcuts
   (console only; the wizard makes them on its Ready page from the `##RESULT` lines).

Every stop prints "SETUP STOPPED: <what> / <what to do>" and that a rerun skips finished steps. Every run is
logged to `gamedata\setup_<date>.log` (transcript); the wizard also writes `gamedata\setup_wizard_<date>.log`
(the complete output). `-NonInteractive` turns every question into a stop.

### Disc images and archives (`gamefiles.ps1`, 2026-12-30)

- **The project still never decrypts and holds no keys.** For `.iso .wbfs .rvz .wia .gcz .ciso` the setup runs the
  player's own `DolphinTool.exe` (`extract -q -g`). Looked for: `-DolphinTool` (the file, `Dolphin.exe` or a folder),
  the place it was last time (`gamedata\dolphintool.txt`), PATH, `Dolphin*` in this folder / Program Files /
  `%LOCALAPPDATA%\Programs`, Dolphin's shortcuts. Never next to the image or in Downloads: a program that came with
  a download is not run unasked. Not found: `wrong-input dolphintool ...` (RecompLauncher's optional input of that
  name; "Select DolphinTool.exe" in our launcher).
- `.zip .7z .rar` with an image or an extracted folder (any depth) are unpacked with 7-Zip, or Windows' `tar.exe`
  (older Windows 10 versions may read only ZIP). Password: a clear stop. No archives inside archives.
- Any part of a split copy stands for all of it (`.part2.iso` -> `.part0.iso`, `.wbf1` -> `.wbfs`, `.part2.rar` ->
  `.part1.rar`); a folder that holds an image works like the image.
- The game ID is read from the image's unencrypted header first, so another game is refused before extracting.
- Everything goes into `gamedata\import_tmp` (emptied before and after), is checked there (all 357 hashes) and only
  then moved to `gamedata\extracted`: **DolphinTool returns 0 for a truncated image**, and a bad copy must not replace good files.
- `gamedata\import_source.txt` (path, size, time) skips the extraction on a rerun with the same file.

Checked 2026-12-30 with real dumps: PAL ISO in CleanRip's five parts and in one piece, USA WBFS, the same as RVZ and in a 7z,
the PAL folder as ZIP / 7z with 7-Zip and with tar.exe; refused: Conduit 2, truncated ISO and ZIP, passwords, no game
inside, wrong tool; USA <-> PAL switches; the wizard with `--game-folder <file>`. **Not** checked: RAR, WIA, GCZ, CISO,
split WBFS, RecompLauncher itself with the new inputs.

### Installing the build tools (`buildtools.ps1`, 2026-12-30)

`-InstallTools vs,vulkan,dolphin -AcceptLicenses vs,vulkan` (`-ToolsOnly` stops after step 2). Only missing tools are touched.

| tool | from | checked by | installed with |
|---|---|---|---|
| Visual Studio Community (current) | `aka.ms/vs/stable/vs_community.exe` | signature Microsoft Corporation (the file changes with every release) | `--add` NativeDesktop + recommended, Llvm.Clang, CMake.Project `--quiet --norestart --wait` |
| a Visual Studio 2022+ that lacks parts | its own `Installer\setup.exe` | in Program Files | `modify --installPath ...`, the same parts |
| Vulkan SDK 1.4.363.1 | sdk.lunarg.com | pinned SHA-256 + signature LunarG, Inc. | `--accept-licenses --default-answer --confirm-command install` |
| Dolphin 2609b (only when an image needs it) | dl.dolphin-emu.org | pinned SHA-256 | unpacked into `gamedata\dolphin` (7-Zip or tar) |

- **The player accepts the licences, never the program:** a tick in RecompLauncher (`prepare.options` with a `license`; its
  rules: it starts off), "Accept and install" in our launcher (the page names the terms, a button opens them, the
  highlight starts elsewhere), Yes in the wizard, `y` in the console. Without `-AcceptLicenses` nothing is downloaded.
- The two installers need administrator rights: Windows asks for each. They run outside our job, so Cancel does not end them.
- The uninstaller removes `gamedata\dolphin`, not Visual Studio or the Vulkan SDK.
- For our launcher a stop prints `missing-tools vs,vulkan`.
- New versions: change `url`, `file` and `sha256` together, after a build with that version.

Checked 2026-12-30 in a copy with the tools made "missing", downloads from a local server and the installers replaced by a
log line: every command line, refusals (no licence, wrong hash, changed or foreign signature), Dolphin from download
to 357 verified files. **Not** checked: the real installers on a PC without the tools, the question for permission.

**Shortcut icon from the disc (step 6):** `files\opening.bnr` of the user's own disc is an IMET header + U8 archive;
its `meta\icon.bin` is IMD5 + LZ77 (type 0x10) data holding another U8 archive with `arc\timg\ASE_icon.tpl`, the
97 x 96 RGB5A3 ASE emblem (fallback `raptor_icon_small.tpl`, RGB565). Decoded by a small C# helper in setup.ps1
(U8 / LZ77 / TPL from WiiBrew / YAGCD), drawn into 256 x 256 with alpha and saved as a PNG-in-ICO
`gamedata\conduit.ico` (never packaged: make_package refuses `.ico` / `.png`). Without the banner the shortcuts use
`conduit.exe`'s own icon.

**PC additions:** since c1cec4d windowed runs default to 60 fps, `WRC_RES_SCALE=auto` and fullscreen, and since 2026-11-14 kept dead enemies, frames in flight and frames shown when
made (launcher/main.cpp `apply_pc_defaults`). The ray-traced AO / bounce light / shadows were defaults
too until 2026-12-24; now they are opt-in (`-PcOn ao,gi,shadows`). The setup does not change those
defaults: with the boxes left as they are the shortcuts start `conduit.exe --gamedata <game> --user <user>` directly.
`-PcOff fps,res,fullscreen,bodies,frames,present,preload,shaders,idle,quit|all`, `-PcOn ao,gi,shadows` and `-ResScale 720p|1080p|1440p|4k` write `set` lines into
`play.cmd` (`WRC_FPS=30`, `WRC_RES_SCALE=1`, `WRC_FULLSCREEN=0`, `WRC_RT_*=1`, `WRC_KEEP_BODIES=0`, `WRC_FRAME_DEFER=0`, `WRC_PRESENT_AT_COPY=0`, `WRC_PRELOAD=0`, `WRC_SHADER_SPEC=0`, `WRC_IDLE_FPS=0`, `WRC_QUIT_MENU=0`, or `WRC_PC_DEFAULTS=0`), and the
shortcuts then start `cmd.exe /c "<folder>\play.cmd"` minimised (the launcher takes these only as environment
variables).

## Installation wizard (`setup.exe`)

A Win32 Aero wizard (`PropertySheet` + `PSH_AEROWIZARD`, modal), comctl32 v6, per-monitor DPI v2,
`asInvoker`, static C runtime, our own code only; 664 KB. Built by make_package from the packaged source because
Visual Studio is itself one of the prerequisites on the user's PC. It finds its package folder by looking for
`tools\installer\setup.ps1` next to it or above it (`--root` overrides).

| page | what |
|---|---|
| Welcome | what happens, how long, nothing from the disc in the package, the package version |
| Prerequisites | live checks: Windows 10/11 64-bit, AVX2 + FMA, memory, free disk space, a **Vulkan 1.3 device** (vulkan-1.dll loaded dynamically, no SDK headers: `vkCreateInstance`, `vkEnumeratePhysicalDevices`, apiVersion; CPU devices skipped), **ray queries** (`VK_KHR_ray_query` + `VK_KHR_acceleration_structure`; information only), Visual Studio + C++ workload, clang-cl, CMake + Ninja, the Windows SDK, the **Vulkan SDK** (required), **Python 3.12+** (PEP 514 registry; information only: the setup verifies the files itself, only `tools\disc\verify_extract.py` and the tests use Python), PowerShell 5.1. **Re-check**, **Install what is missing...** (setup.ps1 `-ToolsOnly` in a console window, after a question that names the licences), **Add the Visual Studio parts...** (VS Installer `modify --add ...NativeDesktop --includeRecommended --add ...VC.Llvm.Clang --add ...VC.CMake.Project` after a confirmation), **Get the Vulkan SDK...** (LunarG's page after a confirmation). Next is blocked while a required item fails |
| Game files | the files already in `gamedata\extracted`, a disc image, archive or folder **brought in** ("File..." / "Folder..."), or a folder **used in place**; validated as you type: `sys\main.dol` found, the game ID in `sys\boot.bin`, main.dol's size and **SHA-1** (BCrypt, memoised per file and time). How to extract with Dolphin / DolphinTool is on the page |
| Options | user folder, parallel compiles, the **PC additions** (60 fps, resolution: fit my display / 720p / 1080p / 1440p / 4K class / the Wii's own, fullscreen, RT AO, bounce light, shadows; 60 fps and fullscreen ticked, RT unticked = the game's defaults; the RT boxes are disabled without ray queries) |
| Summary | every choice, the steps with their times, the disk space; Next reads **Install** |
| Progress | step list (✔ / ▶ / ✖ / ○), the current step, a bar (bytes in step 3, Ninja's `[n/N]` in steps 2 / 5), elapsed / time left, the taskbar button's progress, the terminal view (markers hidden). Only Cancel |
| Ready | desktop and Start-menu shortcuts (+ "Uninstall The Conduit" next to the Start-menu one), the **Settings > Apps** entry, "Start the game now", links to the log, the folder and INSTALL.txt |
| Stopped | the engine's `SETUP STOPPED` text, **Retry** (reruns: the steps are idempotent), **Back** to the game files page |

Choices are remembered in `gamedata\setup_wizard.ini`. The engine runs in a job object (`KILL_ON_JOB_CLOSE`,
below-normal priority, one inherited pipe): Cancel ends exactly the engine and what it started.

### Marker protocol (engine -> wizard; one line each, hidden from the terminal view)

| line | meaning |
|---|---|
| `##LOG <path>` | the engine's transcript |
| `##STEP <n>/<total> <title>` | step n begins |
| `##PROGRESS <done>/<total>` / `##PROGRESS -` | the step's progress (at most one per percent) / busy |
| `##STOP <text>`, `##STOP+ <more>` | why it stopped (exit 1) |
| `##RESULT exe\|args\|target\|targetargs\|workdir\|icon <value>` | what the shortcuts start (`target` / `targetargs`: conduit.exe, or cmd.exe + play.cmd when PC additions are off) |
| `##RESULT removed\|kept\|readme\|rootgone <value>` | the uninstall engine's result |
| `##DONE` | finished (exit 0) |

There is no `##NEED` here (a mid-run decrypt page): this project never decrypts. The wizard has no field for
DolphinTool: when it is not found, the stop says to put Dolphin's folder into this one and press Retry.

### Install record and Settings > Apps

`gamedata\install_manifest.ini` (UTF-16): `[install]` title RCJP8P / root / version / date;
`[items]` `log`, `choices`, `build`, `game` (or `game_external` for a folder read in place: never removed),
`verified`, `generated`, `user`, `play`, `icon`; `[shortcuts]` desktop / start / uninstall (written by the Ready
page before each shortcut); `[registry]` key. The Settings > Apps entry is
`HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\wrc-RCJP8P-<FNV-32 of the folder>` (per user, no
administrator rights): DisplayName "The Conduit for Windows", DisplayIcon (`gamedata\conduit.ico`), DisplayVersion
(the package date), Publisher "private build (static recompilation)", InstallLocation, `UninstallString
"<folder>\setup.exe" --uninstall`, InstallDate, EstimatedSize, NoModify / NoRepair.

## Uninstall (`setup.exe --uninstall`)

The uninstall wizard and engine, with this project's categories:

1. `setup.exe --uninstall` (Settings > Apps, the Start-menu shortcut, or by hand) copies itself and `uninstall.ps1`
   to `%TEMP%\conduit-uninstall-<pid>-<tick>\` and starts that copy (`--from-temp --root <folder>`), so the folder
   it came from can be removed. The copy (0.7 MB) stays in %TEMP% until the next uninstall starts, which deletes
   stale copies with plain file deletes (see "Windows Defender" for why there is no self-deletion). Logs stay in
   %TEMP% (`conduit_uninstall_<date>.log`, `conduit_uninstall_wizard_<date>.log`).
2. **Welcome:** the folder and what the record lists with sizes. Refused without an install record (title RCJP8P
   plus VERSION.txt / MANIFEST.txt; says how to remove the folder by hand) and while any process runs from the
   folder (Re-check).
3. **Keep:** "Keep my saves and settings" (the user folder) and "Keep my extracted game files", **both ticked**:
   nothing of the user's is removed unless they untick it, and removing the saves asks once more ("cannot be
   undone") when Uninstall is pressed. Game files read in place elsewhere show "outside this folder: never touched".
   The program (the package's files from `MANIFEST.txt`, build, generated, play.cmd, icon, logs, stamps) always goes.
4. **Summary**, **Progress**, then **Done** (removed n files / GB, what was kept, README-kept.txt) or **Stopped**
   (Retry continues; Back changes what to keep).

The engine (`uninstall.ps1 -Root <folder> -Keep saves,game|none [-Wizard] [-Log <file>]`, console use lists the plan
and asks first) removes **only what the record lists** plus `MANIFEST.txt`'s files, never a path outside the folder
or behind a junction / symbolic link (links are removed as links), refuses a folder that is a link, a drive root or
a system / profile folder, and a running game. Then the shortcuts (only `.lnk` files whose target is inside the
folder, or cmd.exe starting this folder's play.cmd) and the registry key (only when its InstallLocation is this
folder), then the record. A failure keeps the record, the shortcuts and the key so Retry finishes the job. The
folder itself goes only when nothing is left; otherwise `README-kept.txt` says what stayed.

## Package (`tools\installer\make_package.ps1`)

`git archive HEAD` (commit first) without `CLAUDE.md`, the script itself and `docs\images` (screenshots of the
running game); `INSTALL.txt` to the top, `VERSION.txt` ("The Conduit for Windows <version>, source revision <rev>, packaged
<date>"), `TheConduit.exe` built in `package\build_TheConduit` (-j 3, below normal; `setup.exe` only with
`-WithWizard`, in `package\build_setup`), `MANIFEST.txt` ("<size>\t<path>" per
file). **Refused** (deleted, exit 1) when any file could hold game data, keys or build output: Wii disc / game file
types (`.dol .rel .iso .wbfs .rvz .ciso .gcz .wia .gcm .gcs .bnr .tpl .brres .arc .u8 .bik .thp .wad .tik .tmd .cert
.bin .img .dkey .key`), images and icons (`.png .jpg .jpeg .bmp .ico`), captures / recordings / logs (`.gxcap .wav
.dmp .log`), build output (`.exe .dll .obj .lib .pdb .ilk .exp` except `TheConduit.exe` / `setup.exe` at the top), the folders gamedata,
userdata*, generated*, build*, package, logs, captures, and files over 20 MB. `-SelfTest` plants 12 such files in a
scratch copy and requires every one to be refused. The zip is `package\TheConduitRecomp-<version>-Windows-x64.zip`
(`-Version v0.1.0`; without it the revision): the release file, with `recomplauncher.json` and `TheConduit.exe` at
its top. Releases carry no installer (RecompLauncher takes portable zips only), so the wizard is opt-in.

    powershell -ExecutionPolicy Bypass -File tools\installer\make_package.ps1 -Version v0.1.0 [-SelfTest] [-WithWizard]

## RecompLauncher (`recomplauncher.json`, `TheConduit.exe`)

[RecompLauncher](https://recomplauncher.com) installs a release zip and runs a setup step on the player's PC
(its docs/ADD-SUPPORT.md). `recomplauncher.json` (top of the repo and of the zip; checked against
https://recomplauncher.com/schema/recomplauncher.json) says:

- **Inputs** `game`: a disc image, an archive or the extracted folder; no `check`, since that covers all formats of an
  input and an archive's ID cannot be read (the setup refuses wrong copies itself). `dolphintool` (role `other`, optional):
  DolphinTool.exe, for when the setup does not find Dolphin.
- **Setup step** `TheConduit.exe --prepare --game=<path> [--dolphintool=<exe>]`: runs `setup.ps1 -Launcher` without a window.
  `keeps_copy`: the files are copied into `gamedata\extracted` (`folders.game`), so after a new release the step
  runs without `--game` and rebuilds from that copy. `done`: `build\release\conduit.exe` and
  `build\release\wrc_release_stamp.txt`.
- **Options** of the setup step: Visual Studio, the Vulkan SDK (each with its licence, off until ticked) and Dolphin (on):
  `--install=<tool>` and `--accept-license=<tool>`, each once per tool.
- **Start** `TheConduit.exe [--set=WRC_NAME=value ...]`: starts `build\release\conduit.exe`; each `--set=` is one
  `WRC_*` switch for this run (the settings page: display, ray tracing, gameplay, controls, advanced) and wins over
  the launcher's own `settings.ini` (docs/LAUNCHER.md; keep the two lists in step). RecompLauncher has menus of its
  own, so a start by it goes straight into the game. With
  `RECOMPLAUNCHER_DATA` set, saves go to `<data>\user` (`saves`: the NAND title folder) and the log to
  `<data>\logs\game.log` (five kept). Exit code 3: not built yet.

`setup.ps1 -Launcher` is the wizard's engine with the launcher's protocol instead of the marker lines: one
`progress <0..1> <step title>` per step and per percent of the long steps (UTF-8), the reason last when it stops
(`SETUP STOPPED: ...`, exit 1), `wrong-input game <reason>` (or `wrong-input dolphintool <reason>`) first when the game files are missing, of another
game or do not match the hashes. No shortcuts, no registry entry, writes only inside the release folder (and
`RECOMPLAUNCHER_DATA`). **Already built:** the release stamp holds `VERSION.txt` and the verified-files stamp; it
is deleted before the build and written after the last step. When the step runs without `--game`, the exe exists
and the stamp matches, it prints `progress 1 Already built` and exits 0 at once. A stopped run leaves no stamp,
so the next run continues (every step skips what it finds done). No self-update anywhere.

## Tests without a person (`setup.exe` switches)

- `--preview <dir> [--preview-dpi 96]`: all 12 install pages with sample data as PNG; `--uninstall --preview <dir>`:
  the 9 uninstall pages.
- `--auto [--offscreen] [--snap <dir>] [--extracted | --game-folder <dir> [--in-place]] [--user <dir>] [--jobs n]
  [--pc-off <list>] [--pc-on <list>] [--shortcut-dir <dir>] [--register] [--start-game] [--cancel-after <s>] [--engine-args "..."]`:
  presses Next on every page and Finish on Ready; exit 0 ready, 1 stopped, 4 a page refused, 5 a shortcut failed.
  `--register` writes the Settings > Apps entry (off by default with `--auto`).
- `--uninstall --auto [--keep saves,game|none] [--offscreen] [--snap <dir>] [--result-file <file>]`: the same for the
  uninstall wizard. The first process ends at once (as without `--auto`: waiting would hold `setup.exe`, which the
  uninstall removes, and the copy would refuse "a process running from the folder"); the %TEMP% copy writes
  `exit <code>` to the result file when it closes.
- `WRC_SETUP_TRACE=<file>` logs stages; `WRC_SETUP_ONSCREEN=1` keeps `--offscreen` / preview windows visible.

## Windows Defender (2026-11-12)

After the first complete automated uninstall run, Defender classified that `setup.exe` (build 70b58eb) as
**`Trojan:Win32/Bearfoos.A!ml`** (a machine-learning verdict, severity 5) and quarantined the test install's copy,
then the package's copy by hash. The same ID has hit unrelated small tools
before, so it is a generic false positive on small unsigned tool programs. Two earlier
builds ran the install twice without a detection; the verdict came only after the uninstall chain ran end to end:
self-copy to %TEMP% -> hidden PowerShell (`-ExecutionPolicy Bypass`) deleting ~400 files -> a hidden
`cmd /c ping -n 3 127.0.0.1 >nul & rd /s /q <copy>` (a common self-deletion trick). That chain is what droppers and
wipers do. The self-deletion is gone since 993c98f (stale copies are removed at the next uninstall start); the
self-copy to %TEMP% stays (NSIS and Inno Setup uninstallers do the same). Builds 993c98f and 34dc7dd then ran two
full install + uninstall rounds without any new detection.

Not solved for other PCs: an unsigned `setup.exe` without reputation can still meet SmartScreen ("Windows protected
your PC" -> More info -> Run anyway) or another ML verdict. Ways out, none decided yet: sign `setup.exe`
(and `conduit.exe`) with a code-signing certificate; submit a flagged build to Microsoft as a false positive
(https://www.microsoft.com/wdsi/filesubmission: that sends our binary to an outside service); or ship only
`setup.cmd` (`make_package.ps1 -SkipWizard`). The quarantine entries of 70b58eb stay in this PC's Defender history
(Windows Security > Protection history).

## Verification

**Automated dry run (2026-11-12, packages of 3504169 / 70b58eb / 993c98f / 34dc7dd).** Package: 150 files,
1.9 MB, zip 0.7 MB; `-SelfTest` refused all 12 planted files. Test folder `D:\ConduitTest\The Conduit` (a path
with a space), game files from a hard-linked copy of the extracted DATA partition (`D:\ConduitTest\disc`, 357
links), `--jobs 3`, shortcuts into `D:\ConduitTest\shortcuts`, `--register` (the HKCU entry), `--snap` pages.

| run | what | result |
|---|---|---|
| install 1 | `--game-folder` (copy) | stopped at step 3 after the copy: `Measure-Object { }` is not PowerShell 5.1 (fixed, 3504169) |
| install 2 | the same again (Retry path) | exit 0, 2 min: copy resumed ("357 were there already"), 357 files verified, recompile 2 s (17,960 functions, 66 files), build 2.1 min at -j 3, icon from `ASE_icon.tpl`, 3 shortcuts (target, arguments, working folder, icon checked), HKCU `wrc-RCJP8P-018df4cc` with every value |
| boot | the shortcut's command line + `--headless --seconds 30`, muted, below normal | exit 0, a steady 30 frames/s, no errors (the 30 s heartbeat thread dump only) |
| uninstall 1 | `--keep saves,game` | first try exit 4: the waiting first process counted as "running from the folder" (fixed, 70b58eb); then exit 0: 394 files / 1.2 GB removed, `userdata\`, `gamedata\extracted\` (357 files) and README-kept.txt stayed; shortcuts, HKCU entry and the %TEMP% copy gone. Then the Defender verdict above (fixed, 993c98f) |
| install 3 + uninstall 2 | `--extracted` into the kept folder, then `--keep none` | install exit 0 in 156 s (kept files found and re-verified); uninstall exit 0, 751 files / 3.6 GB removed, but the folder stayed because of the first uninstall's README-kept.txt (fixed, 34dc7dd) |
| install 4 + uninstall 3 | `--game-folder --in-place --pc-off ao,gi`, then `--keep none` | install exit 0 in 151 s: `game_external` recorded, play.cmd with `WRC_RT_AO=0` / `WRC_RT_GI=0`, shortcuts to `cmd.exe /c play.cmd` (minimised, disc icon); uninstall exit 0: the folder is gone, the in-place files untouched (357, main.dol SHA-1 unchanged), shortcuts and HKCU entry removed, the older %TEMP% copy cleaned |

Also checked: both engines parse; `setup.exe --preview` / `--uninstall --preview` render all 12 + 9 pages (looked at
by eye at 150 %); the banner icon decodes with correct alpha; Defender's detection list after rounds 3 and 4.

**Not tested yet:** the wizard by hand (a person clicking, real desktop / Start-menu shortcuts and the Apps entry
opened from Settings > Apps: docs/LIVE_TESTS.md), a visible start of the installed game through its shortcut, a PC
without Visual Studio / the Vulkan SDK (the VS Installer and LunarG buttons), Cancel during the build
(`--cancel-after`), the game running during an uninstall (the refusal), and the console path `setup.cmd`.
