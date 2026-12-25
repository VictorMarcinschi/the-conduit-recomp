# The USA version (RCJE8P)

Status 2026-12-25: **works, checked with a real disc's files** headless and live; not yet played through.

## What differs from the European disc (RCJP8P)

Compared file by file (SHA-1) on 2026-12-25, 357 files each. **354 are identical, `sys/main.dol` among them**
(SHA-1 `3f6d15538f7c3634efb350760ea837e0cb367ac0`), so every address of the project applies unchanged and
`tools/recomp/config/RCJP8P/` serves both discs. The three others:

| File | Difference |
| --- | --- |
| `files/CDGame.txt` | `PAL OFF` (Europe: `ON`) and `REGION 0` (Europe: `1`) |
| `sys/boot.bin` | the disc header (game ID) |
| `sys/fst.bin` | the file table (same names) |

Outside `sys` and `files` the ticket, TMD, hash table and region data differ too; the project's setup does not use them.

The image used was a WBFS without update partition, made from the Redump image with CRC32 `5b1d3809`, SHA-1
`d557b7123dc6e58f1f1ec9de164fb6b70a2440a7` (per the note beside it). DolphinTool's check found errors only in unused
blocks. The SHA-256 given in the request for support (`8204bb01...e345`) could not be compared: a WBFS does not
give back the full image.

## What the project does with a USA disc

- **Setup:** every file against `tools/recomp/config/RCJE8P/extract_sha1.txt`; the wizard checks `main.dol` first.
  `sys\` is always copied: `boot.bin` and `fst.bin` have the same size on both discs, so copying a USA disc over a
  European one used to keep the European ones.
- **Runtime**, from the disc's game ID: title ID 00010000-52434A45 (own save folder), TV format NTSC, SYSCONF region
  USA / NTSC, `setting.txt` USA. A user folder last used with the other region gets SYSCONF and
  `setting.txt` written again; saves are per region and stay.

## Checked (headless, Release)

Setup with a European copy, then the USA disc over it, then one changed byte (refused); menus, a new profile saved
and shown again after a restart; 03_01 from the briefing into play (walking, turning, firing) at 30 fps. Seen
live (visusa1, 4K / 60 fullscreen, 4 minutes: movies, new profile, mission 1): "Good". Open: longer play, loading
mid-mission progress after a restart.
