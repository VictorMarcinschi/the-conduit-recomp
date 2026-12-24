# The USA version (RCJE8P)

Status 2026-12-24: **experimental**. Nobody on the project has a USA disc. Everything below about its program
is indirect evidence; the setup checks the one thing that matters on the user's own files.

## The question

All of the project's addresses (`tools/recomp/config/RCJP8P/`, `runtime/os/corpses.cpp`, ...) belong to the
European `main.dol`, SHA-1 `3f6d15538f7c3634efb350760ea837e0cb367ac0`. Is the USA `main.dol` the same file?

## Evidence that it is

- **Published cheat codes.** The USA and European lists on
  [Cheat Happens](https://www.cheathappens.com/15307-Nintendo_Wii-Conduit_The_cheats) have identical hook addresses
  and code for four gameplay codes: 0x8009DE7C (health), 0x800E4684 (ammo), 0x800E3BAC (jump), 0x800E4678 (speed).
  In our European `main.dol` each address holds exactly the instruction the code re-executes. If the USA
  list is genuine, the code around these four places sits at the same addresses in both versions. Weak point: the site may have copied
  one region's list to the other (it was not possible to read the original USA list).
- **The 60 fps patch** on the [Dolphin wiki](https://wiki.dolphin-emu.org/index.php?title=The_Conduit)
  (0x8074DDDC) is listed as region-free.
- **Dates.** [Hidden Palace](https://hiddenpalace.org/The_Conduit_(May_29,_2009_prototype)) says the executable of
  the USA prototype of May 29, 2009 matches the final retail build. The European disc's `CDGame.txt` has
  `GAME_VERSION Fri May 29 23:12:48 -0500 2009`.
- **The region is data.** The European `main.dol` holds no game ID; `CDGame.txt` has `PAL ON` and `REGION 1`.

No page read showed a USA `main.dol` hash, so this is likely, not proven.

## Known differences

Release 2009-06-23 (USA), 2009-07-10 (Europe). Languages: English, French, Spanish (USA, search listing of Redump);
English, French, German, Spanish, Italian (Europe). The data files therefore differ; how much is unknown.

Disc image SHA-256 given in the request for support: `8204bb014b12817069dc009edc88506e739bc26a3cbd16d9f3e9ad65e019e345`.
No public listing of it was found, so it is not checked anywhere.

## What the project does with a USA disc

- **Setup / wizard:** accept RCJE8P only when `main.dol` has the SHA-1 above; otherwise they stop and print its SHA-1.
  The other files are checked by the disc's own file table (presence and size), as there is no hash list yet.
- **Runtime**, from the disc's game ID: title ID 00010000-52434A45 (own save folder), TV format NTSC, SYSCONF region
  USA / NTSC, `setting.txt` USA. A user folder last used with the other region gets SYSCONF and
  `setting.txt` written again; saves are per region and stay.
- `tools/recomp/config/RCJP8P/` serves both discs.

## Wanted from someone with a USA disc

1. `python -I tools/disc/verify_extract.py <extracted DATA> --hashlist usa_sha1.txt`: the output and the list
   (hashes, sizes and file names only, no game data). It becomes `config/RCJE8P/extract_sha1.txt`.
2. Boot, menus, a level, a save and a reload.

If `main.dol` is another file after all, RCJE8P needs its own config folder: the European functions are matched to
the USA ones, and every address in `hle.txt`, `symbols.txt`, `analysis.txt` and the runtime is moved over.
