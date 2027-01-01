<p align="center"><img src="docs/images/corridor-4k-rtao.jpg" alt="The Conduit running natively on Windows at 4K" width="100%"></p>

# The Conduit Recomp

<p align="center"><a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a></p>

A native Windows build of High Voltage Software's *The Conduit* (Wii, 2009), made by **statically
recompiling** the game's own PowerPC (Broadway) code into C++ and compiling that into a Windows x64
executable. There is **no emulator** underneath: the game's code runs as x86-64 code, the Wii's
operating system and IOS services are reimplemented natively, the GX graphics chip's commands are
translated to Vulkan, and the DSP's audio work (AX) is mixed by native code.

**You need your own copy of the game.** This repository contains no game code, no game assets and no
keys. The one thing made by running the game is a list of its functions' addresses, with hashes and counts of how
often each part ran (`tools/recomp/config/RCJP8P/guest.profdata`); the compiler uses it to make the result faster. You build the executable on your own PC from your own disc;
the result stays on your machine. The project never decrypts anything: a disc image is extracted by
your own copy of Dolphin, or by you with a tool of your choice.

Target: **RCJP8P** (Europe / PAL, English, French, German, Spanish, Italian).

**USA (RCJE8P)** works too: its `main.dol` is byte-identical to the European one, and only the region settings
differ ([docs/USA_RCJE8P.md](docs/USA_RCJE8P.md)).

## Screenshots

Captured from the recompiled game running on Windows; resized only.

![Level 03_01 corridor at 4K internal resolution with ray-traced ambient occlusion](docs/images/corridor-4k-rtao.jpg)
*A Washington service corridor at 4K internal resolution and 60 fps, with the optional ray-traced
ambient occlusion on (`WRC_RT_AO=1`).*

| | |
|---|---|
| ![The airport terminal, level 02_01](docs/images/airport-02_01.jpg) | ![A burning Washington street, level 07_01](docs/images/street-07_01.jpg) |
| *The airport terminal (02_01), native resolution.* | *A Washington street under the alien sky (07_01), native resolution.* |

## Features

- **The Wii game, natively on PC:** boot, menus, profiles and saves (written to an emulated NAND in
  `userdata/`, in the console's own format), Bink movies with sound, Scaleform menus, and the
  campaign levels (every chapter from 01 to 09 starts and renders). The game's own Bluetooth / WPAD / KPAD stack runs unchanged against an
  emulated Bluetooth adapter with a virtual Wii Remote and Nunchuk.
- **Keyboard and mouse,** shooter-style: the crosshair stays centred and the mouse turns the view
  1:1, WASD moves, the game's own actions are on PC keys. The game's menus keep the pointer, which
  follows the mouse. Bindings: [docs/INPUT.md](docs/INPUT.md).
- **Xbox and PlayStation controllers,** played like a twin-stick shooter: the crosshair stays centred and the right
  stick turns the view, with its own speed, response and invert settings. Keys and buttons can be rebound.
- **Button pictures of what you hold:** the game's hints show keys, Xbox or PlayStation buttons instead of the
  Wii Remote's (`WRC_PROMPTS=0` turns it off), and **F1** shows a map of all controls
  ([docs/PROMPTS.md](docs/PROMPTS.md)).
- **A launcher,** `TheConduit.exe`: play, settings, controls and set-up in one menu, with mouse, keyboard or
  controller ([docs/LAUNCHER.md](docs/LAUNCHER.md)).
- **60 fps,** using the engine's own 60 fps mode (game time follows wall time, so movement, physics
  and fire rates stay correct): `WRC_FPS=60`.
- **Higher internal resolution,** up to 8x the Wii's (`WRC_RES_SCALE=720p|1080p|1440p|4k` or a factor):
  the 3D scene, depth of field and post effects render at the higher resolution, while copies the
  game reads back on the CPU stay at native size so gameplay logic is unchanged.
- **Window and fullscreen:** resizable window, borderless fullscreen with F11 / Alt+Enter
  (`WRC_FULLSCREEN=1`), Vulkan swapchain presentation.
- **Optional ray tracing** on top of the original look (off by default, each with a hotkey to compare live
  once the game was started with it):
  - ambient occlusion (`WRC_RT_AO=1`, **F6**),
  - one-bounce indirect light that picks up the colour of nearby surfaces (`WRC_RT_GI=1`, **F7**),
  - shadows of the game's own local point / spot lights, such as rotating alarm beacons
    (`WRC_RT_SHADOWS=1`, **F8**).
- **Dead enemies stay** where they fell until the next level loads instead of dissolving after a few
  seconds (`WRC_KEEP_BODIES`, on by default in windowed runs).
- **Performance work:** the GX command processor runs on its own thread, EFB copies to textures and
  depth copies stay on the GPU, GPU work is submitted early within the frame. On the test PC
  (RTX 5080) the game holds 60 fps at 4K in most scenes with all ray-traced effects on.
  Details: [docs/PERFORMANCE.md](docs/PERFORMANCE.md).
- **Tools for developers:** headless runs with scripted input, screenshots, GX frame capture and a
  standalone replay tool (`gxreplay`), a sampling profiler, a function-entry trace build, and
  differential tests of every PowerPC instruction the game uses.

## What you need

- **Your own copy of The Conduit (PAL, RCJP8P)**, dumped from your own disc (for example with
  CleanRip on a Wii). Expected image:

  | Field | Value |
  |---|---|
  | Game ID | RCJP8P (Sega) |
  | Image size | 4,699,979,776 bytes |
  | SHA-1 (full ISO) | `4243b17e94438fb45eb3a940ee5b5b444cc96c8d` |
  | MD5 | `f634e02cd78096459411182b66207f8f` |
  | CRC32 | `ACF43A74` |

  The setup takes a disc image (ISO, also CleanRip's `.part0.iso` pieces; WBFS, RVZ, WIA, GCZ, CISO), the
  extracted DATA partition, or a ZIP, 7z or RAR holding either.
- **[Dolphin](https://dolphin-emu.org/download/)** for a disc image: the setup runs its `DolphinTool.exe`
  to extract the game, because this project contains no keys and never decrypts. Not needed when the DATA
  partition is already extracted (Dolphin or Wiimms ISO Tools can do that).
- **A Windows 10/11 x64 PC** with a CPU that supports **AVX2 and FMA** and a **Vulkan 1.3** GPU.
  Ray-traced effects need a GPU with Vulkan ray queries (`VK_KHR_ray_query`).
- **Build tools:** Visual Studio 2022 or newer with the C++ workload and its clang-cl / CMake /
  Ninja components, the [Vulkan SDK](https://vulkan.lunarg.com/) 1.3 or newer (for the headers,
  loader and `glslangValidator`). The set-up can download and install both, and Dolphin, once you accept
  their licence terms. Python 3.12 is only for the developer tools.

## Installing a release

Each [release](https://github.com/VictorMarcinschi/the-conduit-recomp/releases) is a portable zip,
`TheConduitRecomp-<version>-Windows-x64.zip`, with no game data and no installer: unpack it into a
folder of its own. The game is then built on your PC from your own disc image or extracted DATA partition (the
build tools in [What you need](#what-you-need) are installed first if they are missing and you allow it; the
build then takes 5 to 15 minutes):

- **With [RecompLauncher](https://recomplauncher.com):** add the game, choose your disc image, archive
  or extracted folder when it asks and press Set Up (it runs `TheConduit.exe --prepare`, from `recomplauncher.json`).
  Its settings page has the PC additions; saves go to `recompdata\user`.
- **With `TheConduit.exe`:** start it, choose Set Up and select your disc image, archive or extracted folder.
- **In a console:** `setup.cmd -Game "<your disc image, archive or extracted folder>"` in the unpacked folder does the
  same in a console and makes `play.cmd` and shortcuts. Start the game with `TheConduit.exe` or
  `play.cmd`.

Each way every game file is checked (size and SHA-1) before anything is built; a rerun skips what
is already done. Details: [docs/PACKAGING.md](docs/PACKAGING.md); the
player's guide is `INSTALL.txt` in the zip. The manual steps follow.

## Building

### 1. Check your disc image

Reads only the unencrypted header and partition table:

```bash
python -I tools/disc/discinfo.py "path\to\The Conduit (Europe).iso"
```

It must report region PAL, an UPDATE partition at 0x50000 and the DATA partition at 0xF800000
(title 00010000-52434A50, IOS55).

### 2. Extract the game partition

Extract the **DATA** partition into `gamedata\extracted\` inside this repository.

**Dolphin:** add the folder holding the ISO to the game list, right-click *The Conduit* →
**Properties** → **Filesystem**, right-click **Data Partition** → **Extract Entire Partition…**, and
pick `gamedata\extracted` as the target.

**DolphinTool** (command line, ships with Dolphin; `-g` = DATA partition only):

```bash
DolphinTool.exe extract -g -i "path\to\The Conduit (Europe).iso" -o gamedata\extracted
```

**wit:**

```bash
wit extract --psel DATA "path\to\The Conduit (Europe).iso" gamedata\extracted
```

You get `sys\` (`boot.bin`, `bi2.bin`, `apploader.img`, `main.dol`, `fst.bin`) and `files\`. One
extra folder level (such as `DATA\`) is fine.

### 3. Verify the extraction

```bash
python -I tools/disc/verify_extract.py gamedata/extracted
```

This checks the game ID, that every file in the disc's own file table is present with the right
size, and compares every file's SHA-1 with a known-good extraction
(`tools/recomp/config/<game ID>/extract_sha1.txt`: hashes only).

### 4. Build the recompiler and translate the game

```bash
powershell -ExecutionPolicy Bypass -File tools\build.ps1 -Config Release -Target wrc_recomp
```

```bash
build\release\wrc_recomp.exe generate gamedata/extracted/DATA/sys/main.dol tools/recomp/config/RCJP8P/analysis.txt tools/recomp/config/RCJP8P/hle.txt generated
```

All 17,960 functions (1.34 million instructions) of `main.dol` become about 58 MB of C++ in
`generated\` (git-ignored, never share it). Adjust the `main.dol` path if your extraction has no
`DATA\` level.

### 5. Build the game

```bash
powershell -ExecutionPolicy Bypass -File tools\build.ps1 -Config Release
```

The generated code compiles in a few minutes; the result is `build\release\conduit.exe`.

## Running

```bash
build\release\conduit.exe
```

It reads the game from `gamedata\extracted` (`--gamedata DIR` for another place) and keeps saves in
`userdata\nand\title\00010000\52434a50\`. Click into the window to capture the mouse; F2 frees it
and F1 shows the controls. `TheConduit.exe` (built next to it) is the launcher; its settings are in
`userdata\settings.ini`, and variables set by hand win over them.

In a window the PC additions are on by default: 60 fps, internal resolution matching the monitor,
borderless fullscreen, dead enemies that stay, and frames that go to the screen
as soon as they are made. Headless runs keep the console behaviour. Each
feature is an environment variable that turns it off or changes it (ray tracing: turns it on); `WRC_PC_DEFAULTS=0` gives the
console behaviour back. For example, 1440p with ray tracing (PowerShell):

```powershell
$env:WRC_RES_SCALE='1440p'; $env:WRC_RT_AO='1'; $env:WRC_RT_GI='1'; $env:WRC_RT_SHADOWS='1'
build\release\conduit.exe
```

| Variable | Effect |
|---|---|
| `WRC_PC_DEFAULTS=0` | Console defaults (30 fps, native resolution, window) |
| `WRC_FPS=30\|60` | The engine's 30 or 60 fps mode |
| `WRC_RES_SCALE=auto\|n\|720p\|1080p\|1440p\|4k` | Internal resolution (`auto` follows the monitor; factor 1-8) |
| `WRC_FULLSCREEN=0\|1` | Start windowed or in borderless fullscreen (F11 / Alt+Enter toggles) |
| `WRC_PRESENT=gdi\|vulkan` | Presentation path (Vulkan swapchain by default when scaled) |
| `WRC_RT_AO`, `WRC_RT_GI`, `WRC_RT_SHADOWS` `=0\|1` | Ray-traced AO / bounce light / local-light shadows, off by default (F6 / F7 / F8 toggle them in a run started with them; bounce light needs AO) |
| `WRC_RT_REFL=1` | Ray-traced reflections (experimental, off by default; F9 toggles, F5 shows what reflects). `WRC_MATERIALS=<file>` overrides materials per texture hash |
| `WRC_DIRECT_AIM=0` | Use the Wii pointer model for aiming instead of a centred crosshair (mouse and right stick) |
| `WRC_MOUSE_SENS=x` | Mouse sensitivity |
| `WRC_STICK_SPEED=x` | Right stick: degrees per second at full tilt (default 80) |
| `WRC_STICK_CURVE=1` | Right stick: slow near the centre, for fine aiming (default off) |
| `WRC_STICK_INVERT=1` | Right stick: up looks down (default off) |
| `WRC_PROMPTS=0\|1` | Pictures of your keys or controller buttons in the game's hints (default on in a window) |
| `WRC_PROMPTS_DEVICE=keyboard\|xbox\|playstation` | Whose pictures (default: the device used last) |
| `WRC_AIM_ZOOM_SCALE=0` | Same turn per mouse count when zoomed in (default: scaled down with the view) |
| `WRC_KEEP_BODIES=0\|1` | Dead enemies stay where they fell until the next level loads (default on in a window) |
| `WRC_QUIT_MENU=0\|1` | "Quit to Desktop" at the end of the main menu (default on in a window) |
| `WRC_FRAME_DEFER=0\|1` | The renderer records the next frame while the GPU finishes the last one (default on in a window) |
| `WRC_PRESENT_AT_COPY=0\|1` | Each frame is shown when it is made instead of at the next video retrace (default on in a window) |
| `WRC_PRELOAD=0\|1` | Keeps the level's files in RAM (about 0.4-0.7 GB), so the drive is not read while you play (default on in a window) |
| `WRC_SHADER_SPEC=0\|1` | Pixel shaders built per material in the background: less GPU load, same picture (default on in a window) |
| `WRC_IDLE_FPS=0\|20\|30` | Lower frame rate after 30 s without input in the pause menu: less GPU load (default 20 in a window, 0 off) |
| `WRC_ONE_PER_CORE=1` | Asks Windows to use one thread per processor core: can avoid runs that are slow in big fights (default off) |

Developer runs (headless, bounded, scripted input, screenshots, captures):
`tools\boot_headless.ps1` and `tools\boot_visible.ps1`, documented in [docs/RUNTIME.md](docs/RUNTIME.md)
and [docs/GX_RCJP8P.md](docs/GX_RCJP8P.md).

## How it works

| Part | Where | Notes |
|---|---|---|
| Recompiler | `tools/recomp/` | Own Broadway decoder (checked against GNU objdump on every `.text` word), function discovery, jump tables, C++ generator with exact float / paired-single semantics |
| CPU runtime | `runtime/cpu`, `runtime/core` | Guest memory with real mirror aliases, CPU context, indirect-call dispatcher, crash reports |
| OS | `runtime/os` | Guest threads as fibers, native context switching, interrupts at safe points, time base and decrementer |
| IOS | `runtime/ios` | IPC mailbox, FS / NAND / SYSCONF, ES, DI from the extracted files, STM, an emulated Bluetooth adapter (HCI) |
| GPU | `runtime/gx`, `runtime/gpu` | Gather pipe and FIFO, command processor thread, Vulkan renderer with ahead-of-time TEV uber-shaders, EFB copies on the GPU, ray-traced extras |
| Audio | `runtime/audio`, `runtime/hw` | Native AX mixer for the game's DSP command lists, AI DMA timing, WASAPI output |
| Input | `runtime/input` | Virtual Wii Remote + Nunchuk fed from keyboard, mouse and XInput |

The write-ups in [docs/](docs/) go into detail: [discovery](docs/DISCOVERY_RCJP8P.md),
[recompiler](docs/RECOMPILER.md), [runtime](docs/RUNTIME.md), [OS internals](docs/OS_NOTES_RCJP8P.md),
[boot](docs/BOOT_RCJP8P.md), [graphics](docs/GX_RCJP8P.md), [input](docs/INPUT.md),
[performance](docs/PERFORMANCE.md), [live tests](docs/LIVE_TESTS.md).

## Status

Work in progress. The game boots, plays its movies with sound, runs its menus and saves, and its
levels are playable with keyboard and mouse or a controller at up to 4K / 60 fps. Tested on one PC
(Windows 11, RTX 5080). Online play (Nintendo WFC), Wii Speak and WiiConnect24 are out of scope and
report "network unavailable".

## Licence and credits

The source code in this repository is released under the [MIT License](LICENSE). Tools used to
build, analyse and check it, with their licences: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

*The Conduit* is a trademark of SEGA Corporation, developed by High Voltage Software, Inc. and
published by SEGA. Nintendo, Wii, Wii Remote and Nunchuk are trademarks of Nintendo. Vulkan is a
registered trademark of the Khronos Group Inc. Other names are trademarks of their respective
owners. This project is not affiliated with or endorsed by SEGA, High Voltage Software or Nintendo,
and it contains none of their code or assets.
