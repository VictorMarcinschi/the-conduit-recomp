# Strats (the engine's script objects) and dead enemies

Facts found 2026-11-14 (Ghidra decompiles of the strat natives, headless runs census-*, aimcal,
aimbring, aimbring2, ab-keep0 / ab-keep1 in level 02_01). Addresses are this build's (RCJP8P).

## Strat list and fields

- Strat manager pointer at **0x8074F6B4** (.sbss). Live list head at manager + **0x318C** (tail
  + 0x3190), free list at manager + **0x3194**. `FUN_800DD0C0` takes a strat from the free list
  **without an empty check**: running out of strats crashes. Pool in 02_01: **1023** strats, ~700
  free with enemies about (`bodies: strat pool` log line). `ass_SetMaxStrats` writes manager + 0x300C.
- Per strat: next / previous at + 0x268 / + 0x26C, flags at **+ 0x260** (`ass_Remove` ORs 5; bit 4 =
  removed, the searches skip it; the strat leaves the list ~2 s later; bit 31 blinks every frame on
  characters), class flags at **+ 0x264** (what `ass_FirstStratF` / `ass_FirstStratRangeF` /
  `ass_NextStratRangeF` filter on), handle at **+ 0x274** (`id & 0x3FF` indexes a (handle, strat)
  table at the manager; a reused slot gets another handle), type record at **+ 0x27C** with its
  name pointer at + 4 (`ass_PrintStrat`, `ass_FirstStratN`), position floats at + 0x230 / 234 / 238
  (Y up), body yaw at + 0x244 (4096 per turn; facing = (sin, cos) of it in X / Z: yaw =
  atan2(dx, dz)).
- Natives get the strat in r3 and the argument block in r4 (natives with a result: r4 = out,
  r5 = args; the trace reads r5, which holds the args for both kinds here).

## How an enemy dies (Hybrid_Soldier, Hybrid_Suit: one shared AI death path)

Enemies come from spawner strats (`Hybrid_SoldierSpawner`, `Hybrid_SuitSpawner`, `DroneSpawner`,
`TearMiteSpawner`, ...) when the player enters their trigger regions. Alive, an AI strat has class
flags 0x08400490. From the native trace (`WRC_NATIVE_TRACE=1`, now with the strat type and string
arguments):

| t after the kill | what the script does |
|---|---|
| 0 | death animation (`death_headshot3`, ...), class flags -> 0x08400080: bit **0x10** (the AI bit the "no AIs left" regions search for) and 0x400 cleared |
| ~1 s | `bodyfall` sound |
| ~3 s | `ass_SendByStratPtr(7, ...)`, collision radius / offset 0 (no longer collides) |
| ~4 s | **decompose**: `ass_MaterialChange("base" -> "death_decompose", "MIBDessicator")`, glow material alpha 0 (eyes dark), `ass_RestartTextureAnimation`, `ass_SpawnAfter` (`Basic_Death_Dust_*` particle strats on the bones), `ass_SoundPlayTrigger("decay")`, then a shadow fade (`ass_SetShadowColor` every frame) |
| ~7 s | `ass_Remove`; the strat is freed ~2 s later |

The decompose step changes every skin material of the model, in one frame: Hybrid_Soldier `base` ->
`death_decompose`; Hybrid_Suit `puppethead_A` and `puppetsuits_mask` -> `death_decompose` and
`puppetsuits_A` -> **`death_decomposeB`** (run suitmat, `WRC_BODY_TRACE=1`). `ass_MaterialChange` stamps an
animated material with the game clock, so a decompose material starts dissolving from the moment it is set.
The death script loops: if the strat is still there, it runs the decompose step again every ~4.2 s
(and so restarts the dissolve). A dead AI strat that is off screen may stop running its script (no native
calls) and only decompose once it runs again; the game's own removal waits for that too.

## Bodies stay (`WRC_KEEP_BODIES`, a PC default in windowed runs since 2026-11-14, runtime/os/corpses.cpp)

The decompose call is the hook: when a strat calls `ass_MaterialChange` with a `death_decompose*` target, it
becomes a kept body and the call is skipped; a kept body changes no material any more; for a kept body `ass_Remove`, `ass_SpawnAfter`,
`ass_RestartTextureAnimation`, `ass_SoundPlayTrigger` and `ass_SetShadowColor` are skipped too (the
glow change stays). The body keeps its last death-animation pose, its shadow and normal material,
has no collision and no AI class bit, so nothing counts it as an enemy. Strats only freed by a
level load go with it, so bodies stay until the next level loads (also a checkpoint restart that
reloads the level).

Each hooked native's table entry (name, function) and its first code words are checked first; on
a difference the log says `bodies: ... differs: not this build` and nothing is hooked. A kept body is
recognised by strat address plus handle, so a slot reused after a level load is not mistaken for one.

Pool guard: kept bodies hold strat slots. When the free list drops below a quarter of the pool (at
least 64; 255 of 1023 in 02_01) the oldest bodies are released the way `ass_Remove` does it (log
line `bodies: strat pool short`). 

**Heap guard (2026-12-25).** Memory runs out long before the slots. Each package has its own small, fixed strat heap
(type record + 0 -> package, + 0 -> heap; allocator 0x800C2930; free bytes at + 0x14, size at + 0x1C, name at + 0x20), from
which 0x800D8D80 takes a new strat's variables. When it is full the allocator returns 0 and the game clears that address:
a crash (live run of 2026-12-25, chapter 02, after 13.6 minutes, `memset` 0x80004388). In 02_01 the heap "02_99" has
1.82 MB, about 1.6 MB free; a dead Hybrid_Suit holds about 45 KB (variables, weapon, parts), so ~35 bodies filled it.
Now, once per frame, while less than a quarter of a heap is free (or its largest block is under an eighth), the oldest
body of that heap is released, one at a time (four when it is nearly full). So about 25 suits can lie in 02_01.
Runs with the heap filled on purpose (`WRC_DEV_HEAP_EAT`): guard off (`WRC_BODY_HEAP_GUARD=0`) crashes in the same memset
when the next enemies spawn (heapoff); guard on releases the body, its memory is back within 0.1 s, the enemies spawn (heapon).

Checked headless (ab-keep1 / ab-keep0, 02_01, same scripted kill at 84.4 s): without the switch the
soldier is freed at 92.6 s and gone from the picture; with it the strat is still in the list at the
end of the run and the screenshots at ~100 s and ~120 s show the body lying where it fell, not
decomposed. Run keep1: 50 decompose retries of three bodies over 80 s all skipped, no errors.
First live run (livebodies1, 2026-11-14): Hybrid_Suit bodies kept dissolving in a loop: only
`death_decompose` was matched, so the suit's `death_decomposeB` was applied and restarted on every retry.
Fixed (prefix match, and no material change at all for a kept body). Second live run (livebodies2,
F12 captures): the suits no longer dissolved but blinked out and back: the death script also fades the
strat's **alpha** (+ 0x1BC / + 0x1C0) from 1 to ~0 in the half second before its `ass_Remove`, and sets
it back to 1 at the next retry. It writes it through the VM's set-property function **FUN_8009E0AC**
(r3 strat, r5 property id, r6 -> value; jump table 0x8055AEE8, id **33** = alpha, case 0x8009E268
clamps and stores both fields), called directly from the interpreter (0x800E4808 / 0x800E4844),
not through a native; found by a memory diff of the dead strat (`WRC_STRAT_DIFF`, run suitdiff).
The recompiler now wraps that function (`hle.txt` "wrap", docs/RECOMPILER.md) and a kept body
ignores alpha writes (code bytes and the jump-table entry checked first). Run suitalpha2: no alpha
change on the kept suit over ~30 s of retries (before: a fade every ~4 s). **Seen live** in run
livebodies3 (2026-11-14, three suit kills in 02_01): live verdict "looked right".
Not checked yet: other enemy families (Drudge-type enemies in later levels, mites, drones): a
family that dies without `death_decompose` keeps the game's own behaviour (docs/LIVE_TESTS.md).

## Dev tools (runtime/os/corpses.cpp, runtime/input/input.cpp)

- `WRC_STRAT_CENSUS=1`: a host thread walks the strat list every 0.5 s (racy reads, dev only) and
  logs strats appearing (`census: + type addr flags class dist`), flag / class changes and strats
  leaving (`census: - type after N s`), plus a type count every 15 s.
- `WRC_DEV_TELEPORT=<type>:<seconds>[:<count>]` (with the census): puts the player at the next strat
  of that type every 20 s (spawners trigger their enemies), back to where he stood 0.3 s later, and
  1 s after that moves the live enemies it spawned 10 units in front of the player.
- `WRC_DEV_AIM=0` (with the census and `WRC_DIRECT_AIM=1`): turns the player's body yaw to the
  nearest live AI strat whose type contains `WRC_DEV_AIM_TYPE` (default `Hybrid_`); `9` cycles the
  four angle conventions (how convention 0 was found). Pad script `z` (lock-on) + `b` (fire) kill.
  Driver used for these runs: lock-on and fire from 82 s, teleport at 80 s in 02_01.
- `WRC_NATIVE_TRACE=1` now also logs the strat's type name and the strings the arguments point to;
  `WRC_NATIVE_TRACE=2` also logs dead AI strats (class 0x08400000 without 0x10) at every call, at most
  every 0.3 s per native (the first call of a frame only).
- `WRC_STRAT_DIFF=<type>` (with the census): logs every word of the first 0x800 bytes of dead strats
  of that type that changes between census ticks (how the alpha fade was found).
- `WRC_STRAT_DIFF=vars:<type>`: the same for the script variables of live and dead strats (strat + 0x28C; count in the type record
  at + 0x27C). The player's health is in neither block.
- `WRC_DEV_GOTO=<type>:<index>:<seconds>[:<step>]`: puts the player at the index-th strat of a type and leaves him there.
- `WRC_DEV_PATH=<seconds>:x,y,z;x,y,z;...`: moves the player along these points at 10 units per second, so that regions on
  the way trigger. The memorial fight, level 03_16: `36:-160,14,-34;-160,15,-24;-153,17,-14;-146,18,-5;-138,20,3;-146,18,-5;-158,16,-18`
  with `WRC_DEV_AIM_TYPE=Drone`.
- `WRC_DEV_HEAP_EAT=<bytes to leave>:<seconds after the first kept body>`: fills that body's strat heap once.
- `WRC_BODY_TRACE=1` (with `WRC_KEEP_BODIES=1`): logs the bodies' strat heaps every 5 s and every `ass_MaterialChange` of a dead strat with its
  material names (first 200).
