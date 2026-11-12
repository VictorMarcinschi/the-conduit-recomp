# Discovery: The Conduit (PAL, RCJP8P)

Counts in this file are regression checks: when a number changes, find out why.

## Disc image (2026-11-10, `tools/disc/discinfo.py`, unencrypted areas only)

| Field | Value |
|---|---|
| Game ID / maker | RCJP8P / 8P (Sega) |
| Title | The Conduit |
| Disc number / version | 0 / 0 (CleanRip: version 1.00) |
| Wii magic | 5D1C9EA3 |
| Region (0x4E000) | PAL (2) |
| Image size | 4,699,979,776 bytes (single layer) |
| SHA-1 | 4243b17e94438fb45eb3a940ee5b5b444cc96c8d (matches CleanRip dump info, "Verified: Yes") |
| MD5 / CRC32 | f634e02cd78096459411182b66207f8f / ACF43A74 |

Partitions (group 0 of the table at 0x40000; source: WiiBrew "Wii disc"):

| # | Type | Offset | Data offset | Data size | Title | IOS (TMD 0x184) |
|---|---|---|---|---|---|---|
| 0 | UPDATE | 0x50000 | 0x70000 | 176,455,680 | 00010000-00555050 | IOS4 |
| 1 | DATA | 0xF800000 | 0xF820000 | 4,424,597,504 | 00010000-52434A50 ("RCJP") | **IOS55** |

The game runs on IOS55: the HLE IOS reports version 55 (`IOS_GetVersion`, `/dev/es` title queries).

## Extraction (2026-11-10, DolphinTool 2609b `extract -g`, verified by `tools/disc/verify_extract.py`)

Layout: `gamedata/extracted/DATA/{sys,files,disc}` + `cert.bin` (DolphinTool adds `disc/` and the
partition certs; the verifier finds the `DATA` level by itself).

| Check | Value |
|---|---|
| FST files / dirs | **352 / 2** (`files/HomeButton2/`, `files/Movies/`) |
| Present / missing / extra / wrong size | 352 / 0 / 0 / 0 |
| Total bytes (sys + files) | 2,620,211,286 |
| main.dol SHA-1 | `3f6d15538f7c3634efb350760ea837e0cb367ac0` (6,068,096 bytes) |
| main.dol offset in partition (boot.bin 0x420) | 0x3E400 |
| Hash list | `tools/recomp/config/RCJP8P/extract_sha1.txt` (paths, sizes, SHA-1 only) |

File kinds (by magic, then extension):

| Kind | Count | Bytes | Notes |
|---|---|---|---|
| Bink movie (`BIK`) | 22 | 1,257,943,584 | `files/Movies/*.bik`: logos, attract 4:3 + 16:9, level intros, credits |
| `.gcs` (`BGIB` magic) | 168 | 1,029,505,024 | engine container ("WAD"): one per level id + shared `NN_99`, `99_98` (332 MB) |
| `.gcm` (`BGIB` magic) | 141 | 321,519,616 | engine container, one per level id |
| DOL | 1 | 6,068,096 | all game code (no RELs) |
| U8 archive | 11 | 4,241,974 | `HomeButton2/*.arc`: SDK Home-button menu layouts / sounds |
| BRSAR | 1 | 357,088 | `HomeButton2/HomeButtonSe.brsar` (HBM only; game audio lives in the WADs) |
| TPL | 3 | 49,600 | save banner / icons, HBM icon |
| text / csv / bnr | 6 / 2 / 1 | | `CDGame.txt`, `levels.txt`, HBM `config.txt`, `opening.bnr` |

- **Level list:** `levels.txt` has 141 rows (= 141 `.gcm`): episodes `01..09` with sub-levels,
  plus `70_xx` (likely multiplayer maps). Each row: id, author, internal name, date.
- **`CDGame.txt` is the engine's developer config** (High Voltage Software engine; "strat" script
  VM with `.SVM` files; Scaleform UI). Keys of interest for test runs, to be set through a runtime
  file overlay, never by editing the extraction: `LEVEL_SELECT`, `DEMO_LEVEL_SELECT`,
  `LOAD_TO_START_LEVEL`, `START_LEVEL`, `SKIP_MOVIES`, `PERFORMANCE_METRICS`, `DEBUG_TEXT`,
  `DEBUG_FLY`, `DEBUG_CHEATS`, `DEBUG_PROFILE_LABELS`, `USE_CLASSIC_CONTROLLER`, `WAD` (first WAD,
  `99_99`), `PAL`, heap sizes (`HEAPSIZE`, `AUDIO_HEAP_SIZE`, `DISPLAY_LIST_SIZE`,
  `SCALEFORM_HEAP_SIZE`, `DIESEL_HEAP_SIZE`), network (`OFFER_MULTIPLAYER`,
  `DWC_RELEASE_AUTHENTICATION`, `AUTO_HOST`).

## main.dol (`tools/dol/dolinfo.py`)

| Section | Start | End | Size |
|---|---|---|---|
| text0 | 0x80004000 | 0x800064E0 | 0x24E0 |
| text1 | 0x8000B180 | 0x8052E360 | 0x5231E0 |
| data0 | 0x800064E0 | 0x80008DC0 | 0x28E0 |
| data1 | 0x80008DC0 | 0x8000B180 | 0x23C0 |
| data2 | 0x8052E360 | 0x8052E680 | 0x320 (likely .ctors) |
| data3 | 0x8052E680 | 0x8052E6A0 | 0x20 (likely .dtors) |
| data4 | 0x8052E6C0 | 0x80559DE0 | 0x2B720 |
| data5 | 0x80559DE0 | 0x805C8300 | 0x6E520 |
| data6 | 0x8074A260 | 0x8074CBE0 | 0x2980 (inside the BSS range: .sdata) |
| data7 | 0x807526E0 | 0x80755100 | 0x2A20 (.sdata2) |
| BSS | 0x805C8300 | 0x80755130 | 0x18CE30 |

- Entry `0x8000403C`; text 5,396,160 bytes, data 671,680 bytes.
- `__init_registers`: **r1 (stack) = 0x80769130, r2 = 0x8075A6E0, r13 = 0x80752260**.
- The whole program image sits in MEM1 below 0x80770000.

## REL modules

**None.** No REL headers among the 352 files (the U8 archives hold only HBM layouts and sounds).
Everything the recompiler must translate is main.dol; the strat VM's `.SVM` scripts are data
interpreted by game code, not PowerPC. REL linking is not needed for this title (keep the format
notes for the `wii-recomp` skill).

## RVL SDK libraries (from `<< RVL_SDK - LIB release build: DATE (0x4199_60831) >>` strings)

25 version banners, all with SDK build tag `0x4199_60831`:

| Library | Build date | Library | Build date |
|---|---|---|---|
| AI | Jul 30 2008 | NWC24 | Aug 6 2008 |
| AX | Jul 30 2008 | OS | Oct 2 2008 |
| DSP | Jul 30 2008 | PAD | Jul 30 2008 |
| DVD | Jul 30 2008 | PMIC | Feb 10 2009 |
| DWC | Nov 18 2008 | SC | Jul 30 2008 |
| ENC | Jul 30 2008 | SI | Jul 30 2008 |
| EXI | Jul 30 2008 | SO | Aug 6 2008 |
| GX | Sep 11 2008 | SOCKET | Aug 6 2008 |
| HBM | Sep 24 2008 | SSL | Mar 31 2008 |
| KPAD | Oct 10 2008 | VI | Sep 11 2008 |
| NAND | Sep 11 2008 | WPAD | Oct 10 2008 |
| NCD | Aug 6 2008 | NHTTP / NHTTPCREATE | Oct 7 2008 ("UNOFFICIAL") |

Libraries without a banner (MEM, AXFX, AXART, MTX, TPL, ARC, WENC, the MSL C library, NW4R if
present) are to be found by dtk signature matching (next step).

Other code linked into main.dol: **RAD Bink** player (`CBinkPlayer::*`, plays to texture, at most
640x448) and Scaleform GFx (UI), both PowerPC code that gets recompiled like the rest.

## dtk 1.8.4 analysis (2026-11-10, `gamedata/analysis/dtk/`, ignored)

`dtk dol config` + `dtk dol split` (config with `symbols: symbols.txt`, `splits: splits.txt`):

| Count | Value |
|---|---|
| Functions found | **17,938** |
| Bytes of `.text` covered by functions | 0x51E0E4 of 0x5231D0 (99.7 %) |
| Functions named by dtk's signatures | 369 (+ ctor / dtor helpers) |
| Objects written by the split | 1,320 |

Real section names (dtk): `.init` 0x80004000, `extab` 0x800064E0, `extabindex` 0x80008DC0,
`.text` 0x8000B180, `.ctors` (0x308), `.dtors` (0xC), `.rodata`, `.data`, `.bss` 0x805C8300
(0x181F60), `.sdata` 0x8074A260, `.sbss` 0x8074CBE0 (0x5AF8), `.sdata2` 0x807526E0, `.sbss2` 0x80755100.
**`extab` / `extabindex` are CodeWarrior C++ exception tables**: every function with unwind info is
listed with its start and size, a free source of function boundaries for the recompiler.

Named-function layout (link order), from dtk's names:

| Library | Named | Range |
|---|---|---|
| runtime / MSL (`__start`, `memcpy`, `__save_gpr`, `__restore_gpr`, `__save_fpr`, printf family, `__init_cpp_exceptions`) | 92 | `.init` and around 0x80170000, 0x8036xxxx |
| `main` | 1 | 0x80059CD8 |
| OS / PPC (incl. `OSInit`, alarms, threads, `__OSReschedule`, `OSDisableInterrupts`, `PPCSetFpNonIEEEMode`, `__OSPSInit`) | 132 | 0x8013AD8C – 0x80182F74 |
| DVD (`DVDInit`, `DVDLow*`) | 16 | 0x8014A3A0 – 0x80153210 |
| VI | 2 | 0x80155910 – 0x801578F0 |
| GX (`GXInit`, FIFO setup) | 14 | 0x801686F8 – 0x8016E404 |
| EXI / SI / PAD | 18 | 0x80159814 – 0x8018483C |
| **MetroTRK** debugger stub (still linked) | 52 | 0x8018491C – 0x80189D08 |
| IPC / IOS client (`IOS_Open`, `IOS_Ioctlv`, `ISFS_*`, `iosAllocAligned`) | 21 | 0x8018BDB4 – 0x8018F610 |
| NAND | 11 | 0x8019064C – 0x80191E90 |
| SC (`SCInit`, `SCGetLanguage`) | 4 | 0x8019240C – 0x80193F44 |
| ES (`ESP_GetTitleId`, `ESP_DiGetTmd`) | 6 | 0x80210868 – 0x80210DF0 |

The SDK is one contiguous block (~0x8013A000 – 0x80200000) plus later libraries (ES, network,
PMIC) further up; the game and middleware fill the rest. MetroTRK (debugger over EXI / BBA) gets a
native no-op.

### Library init functions from the version banners (`tools/dol/banner_inits.py`)

Each library's `LIBInit` registers its banner with `OSRegisterVersion` through a pointer in
`.sdata` loaded r13-relative. Banner → pointer → `lwz rX, d(r13)` sites → containing function
(dtk boundaries) gives the init of every banner library; it reproduces all of dtk's own names
(OSInit, DVDInit, GXInit, EXIInit, SIInit, NANDInit, SCInit) and Ghidra's r13-aware analysis
agrees on every one. Written to `names_RCJP8P.txt`:

| Library | Init | Library | Init |
|---|---|---|---|
| OS | 0x8013BAA4 | KPAD | 0x801994A4 |
| DVD | 0x8014AF58 | WPAD | 0x8019CAA4 |
| VI | 0x801540DC | ENC | 0x801952C8 |
| PAD | 0x801589E0 | HBM | 0x801F4898 |
| AI | 0x80159998 | NCD / NHTTP / NHTTPCREATE | 0x80355948 / 0x8035CA88 / 0x8035CE20 |
| AX | 0x80159DE8 (+ 0x80159E3C, likely AXInitEx) | NWC24 | 0x803608F4 (+ 0x8036094C) |
| DSP | 0x8016795C | SO / SOCKET / SSL | 0x8036ADE4 / 0x8036BF1C / 0x8036D590 |
| GX | 0x80168828 | DWC | 0x8038B86C |
| EXI / SI | 0x80182690 / 0x80183B50 | PMIC | 0x80518200 (linked with the game code) |
| NAND / SC | 0x801910E0 / 0x8019240C | | |

Libraries without banners (MEM, MTX, AXFX, TPL) are all "recompiled" in the HLE table, so their
exact extent does not change a decision; they get named during Phase 2 from call shapes.

### Ghidra project (`gamedata/analysis/ghidra/RCJP8P`, ignored)

GameCube/Wii loader, language `PowerPC:BE:32:Gekko_Broadway`, seeded with dtk's 17,938 functions
and 2,014 labels (`tools/ghidra/ImportDtkSymbols.java`), r2 / r13 set as constants over all code
(`SetSdaRegisters.java`; without this no small-data references exist), auto-analysis 87 s + 43 s.
Ghidra's "Demangle CodeWarrior" analyzer fails with a null demangler in 12.1.4 (harmless; dtk
demangles). Banner inits renamed `<LIB>Init_guess` there (`SdkBannerInits.java rename`).

## IOS devices, NAND paths, SYSCONF keys (string scan of main.dol, 23,215 strings)

The Phase 4 work list for HLE IOS:
- Devices: `/dev/di`, `/dev/es`, `/dev/fs`, `/dev/stm/immediate`, `/dev/stm/eventhook`,
  `/dev/usb/%s/%x/%x` (WPAD builds `/dev/usb/oh1/57e/305` on IOS55: WiiBrew "/dev/usb/oh1"),
  `/dev/usb/oh0` (likely PMIC / Wii Speak: stub), `/dev/net/kd/request`, `/dev/net/kd/time`,
  `/dev/net/ncd/manage`, `/dev/net/ssl`, `/dev/net/ip/top` (network: "not connected").
- NAND: `/shared2/sys/SYSCONF`, `/title/00000001/00000002/data/setting.txt`,
  `/title/00000001/00000002/data/play_rec.dat`, `/title/%08x/%08x/data` (saves),
  `/shared2/wc24/*` (WiiConnect24: out of scope), `/shared2/DWC_AUTHDATA`, `/meta`.
- SYSCONF keys referenced (35): `BT.BAR BT.CDIF BT.DINF BT.MOT BT.SENS BT.SPKV DEV.BTM DEV.CTC
  DEV.DSM DEV.VIM IPL.AR IPL.ARN IPL.CB IPL.CD IPL.CD2 IPL.DH IPL.E60 IPL.EULA IPL.FRC IPL.IDL
  IPL.INC IPL.LNG IPL.NIK IPL.PC IPL.PGS IPL.SADR IPL.SND IPL.SSV IPL.UPT NET.CNF NET.CTPC NET.PROF
  NET.WCFG NET.WCPC WWW.RST`. The runtime generates a SYSCONF with these (IPL.E60 = EuRGB60 on,
  IPL.PGS = progressive on, IPL.AR = 16:9, IPL.LNG = English, BT.BAR = sensor bar position).
- **No NW4R** (no `NW4R` strings): the engine has its own sound system on top of AX. WPAD / KPAD
  present (`WPADInit()`, KPAD callback warnings); Scaleform GFx, Bink, the strat VM (132 strings).

## Engine containers (`BGIB`, `.gcm` / `.gcs`)

Header 0x1F0 bytes, big-endian: `BGIB`, header size 0x1F0, version 0xA3, 1, WAD name at 0x11
(`Level01_01`, `<Strat Wad>`), author at 0x51, four u32 at 0x84 (`.gcm` 01_01: 0x32EC20 > file size
0x248000, 0x5C78, 0x242332 ≈ payload size, 0x555D: an uncompressed size, a count, a compressed
size, a count), the asset compiler's command line (`-wii -quiet -disableerrors ...`) and the source
(`Maps\01_01.amf` for `.gcm`, `Maps\01_01.ent` for `.gcs`), then a chunk table from ~0x1A0.
- Payloads are **compressed with the engine's own scheme** (entropy 7.1–7.8 bits / byte; not
  zlib / deflate at the obvious offsets). The game's own (recompiled) code unpacks them; the
  runtime never parses WADs. Mapping it fully is needed only for texture packs / debugging tools.
- **Audio:** engine RIFF chunks `RIFF....WAVS` with `guid` and `name` sub-chunks (e.g. voice-over
  `*_vo_*`) inside the episode WADs `NN_99.gcs`; payload entropy ~7.8 fits DSP-ADPCM fed to AX.
- **UI:** `99_98.gcs` (332 MB) holds hundreds of Scaleform SWF / GFx movies (377 `FWS`, 49 `CFX`
  magics) plus a few NW4R sound banks (RSAR / RWSD / RWAR).
- `70_xx` levels are multiplayer maps (`70_00` = "NetzMultiplayerTest").

## HLE decisions (preliminary, to confirm after signature matching)

| Library | Decision | Why |
|---|---|---|
| OS: threads, mutex, cond, message queues, alarms, interrupts | **HLE** | The single-runner priority scheduler, interrupt delivery at safe points and the time base must be native. OSThread / OSMutex structs keep the SDK layout because game code reads them. |
| OS: heap, cache, report, misc | recompiled | Pure software; cache ops become no-ops in the runtime. |
| GX | **recompiled**, FIFO decoded natively | GX writes to the write-gather pipe (0xCC008000) and builds display lists in memory; the native command processor must decode raw FIFO anyway, so HLE of GX calls would duplicate it. Hot paths may be HLE'd later for speed. |
| VI | **HLE** | Frame-buffer presentation, retrace callbacks and forced EuRGB60 / 480p are cleaner natively than emulating VI registers. |
| DVD | **HLE** | DVDOpen / DVDRead(Async) / FST lookups served from the extracted files; no DI emulation. |
| NAND, SC | recompiled, served by HLE IOS `/dev/fs` | They talk to IOS through IPC; implementing IOS fs (as the spec requires) covers them with less surface. SYSCONF / setting.txt generated by the runtime. |
| IPC / IOS | **HLE** at the IOS_Open / Ioctl(v) / Read / Write level | One place for /dev/fs, /dev/di, /dev/es, /dev/stm, /dev/usb/oh1, /dev/net/*. Reports IOS55. |
| WPAD / KPAD | **HLE** at the WPAD layer | Virtual Wii Remote + Nunchuk, always connected, fed by the PC input layer; avoids emulating Bluetooth HID. KPAD stays recompiled if it only reads WPAD (to confirm). |
| AX / AXFX | recompiled | They build command lists in memory and talk to the DSP through mailboxes. |
| DSP / AI | **HLE: native AX microcode** | No DSP LLE: the runtime executes AX command lists natively (mixing, ADPCM / PCM, SRC, ramps, AUX) and outputs via WASAPI. |
| MEM, ENC, MTX, MSL | recompiled | Pure software. |
| PAD / SI / EXI | stub | No GameCube pads, memory cards or EXI devices: "nothing connected". |
| DWC, SO, SOCKET, SSL, NHTTP, NCD, NWC24 | stub ("network unavailable") | Out of scope; NCD / IOS net report no connection so DWC fails cleanly. |
| PMIC | stub ("not connected") | Microphone (Wii Speak) library: out of scope. |
| HBM | recompiled | Home-button menu runs on its own layouts; needs WPAD and AX only. |
| Bink, Scaleform | recompiled | Game-linked middleware; movies decode in recompiled code (no external codec). |

## Compiler

Metrowerks CodeWarrior: "Metrowerks Target Resident Kernel for PowerPC" and "Metrowerks CW runtime
library initializing default heap" strings in main.dol. Code shapes (`_savegpr_*`, jump tables)
to be catalogued in Phase 2.

## Movies / audio

- Movies: **Bink 1** (`BIK` magic), 22 files in `files/Movies/`, decoded by the game's own Bink
  code (recompiled). The game plays them to a texture, at most 640x448.
- Audio: no loose sound banks except the HBM BRSAR; game audio is inside the `.gcs` / `.gcm`
  containers. Format to identify once the container is mapped.

## Regression counts

FST 352 files / 2 dirs; 141 levels; 22 Bink; 0 RELs; 25 SDK banners; main.dol 10 sections,
text 5,396,160 bytes.
