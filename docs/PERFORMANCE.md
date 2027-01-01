# Performance (RCJP8P)

Measured headless on the test PC (RTX 5080), level 03_01 started through the disc overlay
(below), XFB copies per second from the game log, renderer timers from its 5-second line.

| date | build | scene | fps | notes |
|------|-------|-------|-----|-------|
| 2026-11-10 | Debug, renderer synchronous | strap screen | ~5 | readback in write-combined memory (25 ms / frame) |
| 2026-11-10 | Debug, host-cached readback | boot / menus | ~30 | game's own frame rate |
| 2026-11-10 | Debug | level 03_01 | 10.8 | ~450 draws, 75k vertices, 185 display lists, 28 EFB copies per frame; renderer ~45 ms of ~92 ms |
| 2026-11-10 | Release | level 03_01 | 30 | the game's cap; renderer ~0.4 ms per EFB copy (~11 ms per frame) |

- A live run felt very slow in 3D because the visible-run script used the Debug
  build (runtime unoptimised apart from the GX / renderer hot paths). Both run scripts now
  default to `-Config Release`; `-Config Debug` stays for debugging.
- Next renderer items (recomp-d3d12-backend): keep EFB copies to textures on the GPU instead of
  a submit + wait + readback each (28 per frame), CP / submit / present threads, then gate 1
  (p99 <= 33.3 ms over the campaign).

## GPU waits per EFB copy (2026-11-10)

The 5-second renderer line now has GPU busy time per copy (two timestamps per submit) and draws
per copy. Level 03_01 headless: GPU 0.05 ms per copy, but submit + wait 0.8-1.4 ms (submit itself
0.03 ms), ~14 copies per frame = 11-20 ms per frame spent waiting. Input replay of the live
run liveaudio3: phases of 3.5-5 ms per wait at 0.1 ms GPU, then 0.14 ms on the same build in the
next run. Cause of the spread: other programs shared the GPU (one at ~56 % of the 3D engine, another
GPU-heavy program); every wait queues behind their
work. Measure with the GPU otherwise idle, and remove the per-copy wait (next item).

## EFB copies to textures on the GPU (2026-11-10)

Each frame of level 03_01 makes ~28 EFB copies (27 to textures, 1 XFB); every one used to submit,
wait for the GPU and read back (28 waits per frame). Now a texture copy records a readback plus
an encode pass (runtime/gpu/shaders/efb_encode.comp: the texel values the CPU path writes, in the
copy format); a draw that samples it gets them decoded in the texture format it reads
(efb_decode.comp) without waiting. Guest memory is written from the readback at the next resolve
point: the XFB copy, draw done / token (the CPU may read copies after those), a texture lookup
overlapping a copy the GPU path cannot serve (mipmaps, palettes, other layouts), or the 16 MB
readback ring filling up. The 5-second renderer line counts GPU waits per XFB copy by reason.
`WRC_EFB_GPU_TEX=0` restores the old path, `=check` compares every decode with the CPU path.

| level 03_01 headless, Release | waits per frame | EFB copies/s | frames/s |
|---|---|---|---|
| old path (`WRC_EFB_GPU_TEX=0`) | 28 | 517-572 | ~19 |
| GPU path | 2 (XFB 1, sync 1) | 709-776 | ~27 |

Verified: check mode over boot, menus and level 03_01, 10,438 decoded copies texel-identical to
the CPU path, 0 different; Vulkan validation run with no messages; screenshots look right.
Measured with another GPU-heavy program still running. Next: the renderer's
CPU time per frame (~15 ms: vertex loading, copy write-back, the two waits) is the remaining gap
to 30 fps; a CP / submit thread takes it off the game thread.

## Profile of level 03_01 and the next fixes (2026-11-10)

`WRC_PROFILE=<start s>:<seconds>` writes profile.txt next to the log (runtime/core/profiler.cpp).
Level 03_01 at 60 s: half of the game thread was the renderer. Fixed:
- CPU tiling of every texture copy (write_texture_copy, 11.5 %): efb_tile.comp writes the
  guest bytes into the readback ring; the resolve only copies them (check mode: byte-identical
  to the CPU encoder, 17,580 copies).
- clock_arm() signalled the clock thread on every safe point (SetEvent, ~12 %): now only when
  a deadline gets earlier.
Result: level 03_01 headless holds the game's 30 fps cap (147-150 XFB copies per 5 s, was
127-139). Left in the profile: GPU fence waits (~18 %, 2 per frame), vertex loading (~7 %),
texture hashing (~3 %), fiber switches (SelectThread).

## Level 01_01 (the slow live run) and clock signalling (2026-11-10)

`userdata/overlay/level01_01/CDGame.txt`: START_LEVEL 01_01 (same 5-byte edit). Profile there:
SetEvent 8-18 % of the game thread (clock thread re-armed on every safe point; IPC reply tick
every 50 us). Fixed: writers signal only when the clock thread would look too late, guest event
only while the guest idles, reply tick on demand. 01_01 headless now 133-147 XFB copies per 5 s
(27-29 fps; was 96-145). Profile now: renderer ~30 % of the game thread (draws 14 %, of it
vertex loading 6.5 %; resolve 9 %), interrupts / guest callbacks 22 %, thread switches 8.5 %,
game code the rest. Next: the renderer on its own thread (record + submit), which takes the
~30 % off the game thread.

## Command processor on its own thread (2026-11-10)

runtime/gx/command_processor.cpp: the GP (parser + renderer) runs on a CP thread, like the real
GPU next to the CPU. The game thread's bursts move a lock-free write pointer; the CP thread
reads up to it and raises the PE token / finish interrupts; the game thread blocks only when the
FIFO is nearly full (4 KB margin, the real high-watermark stall). Pending EFB copies are still
written to guest memory before draw done / token interrupts, so the CPU sees them when the
game's own sync says the GPU is done. `WRC_CP_THREAD=0` runs the GP synchronously as before.

Level 01_01 headless: GX work on the game thread 30 % -> 2 %; the game thread now spends ~36 %
in its own frame limiter (spinning OSYieldThread until 1/60 s), i.e. spare time; 149-150 XFB
copies per 5 s (the 30 fps cap; was 133-147). Verified: check mode in 03_01 (21,576 decodes,
35,614 tiled copies identical), boot through movies and menus with the liveaudio3 inputs
(screens equal to the synchronous mode at every screenshot, audio 0 underruns, 0 boundary
clicks), Vulkan validation in 01_01 with no messages.
Risk to watch live: the GPU now reads vertex / texture memory later than before (as real
hardware does); a game that rewrote such memory without waiting for draw done would show
flickering or stretched geometry. `WRC_CP_THREAD=0` tells.

## 60 fps: the engine's own mode (2026-11-11, opt-in `WRC_FPS=60`)

The 30 fps cap is a setting of the engine, not a property of the game code. An .sdata word
(0x8074A3E0, 30 on the disc; its settings code, case 0x61 of FUN_8008BD5C, accepts 20 / 30 / 60)
feeds everything before the main loop starts: the limiter target (main loop 0x8005E548 spins on
OSGetTime / OSYieldThread until 1 / fps s), the int fps, the retraces per frame (3 / 2 / 1) and
the first time step. Game time does not assume a rate: each frame FUN_800DD6E8 sets
dt = measured frame time (us * 1e-6, clamped to at most 1 / 15 s, no lower clamp) times the
time scale, and adds it to the game clock (float seconds at 0x80624A58, dt at 0x80624A44).
Decompiles: gamedata/analysis/decomp/frame_loop.c, fps_setting.c, fps_setting2.c.

`WRC_FPS=60` (runtime/os/frame_rate.cpp) writes 60 into the setting before `__start`, after
checking the value (30) and the code bytes of the init switch and of the dt computation; a
mismatch leaves the game at 30 with an error line. Unset: 30, as before. No code is patched and
nothing is special-cased per scene: movies, menus and loading run the same loop at the new target.
`WRC_FPS_PROBE=1` (on with `WRC_FPS`) logs every 5 s the game clock against wall time, the last
dt and the setting. The 5-second renderer line now starts with frames/s (XFB copies).

Headless, Release, start through the overlay, A every 3 s from 10 s. **Two other programs
ran on the machine the whole time** (one at ~53 % of the GPU's 3D engine and two
cores, another on two more cores), so these are lower bounds:

| run | level | setting | frames/s in gameplay (5 s windows) | game clock / wall time | dt |
|---|---|---|---|---|---|
| fps30prof | 03_01 | 30 | 28.2-30.0 (one loaded stretch 15-21) | x0.98-1.00 (x0.69-0.80 in that stretch) | 33.34 ms |
| fps60prof | 03_01 | 60 | 53.5-60.0 (dips 45-51) | x0.98-1.00 (x0.93-0.96 in the dips) | 16.67 ms |
| l0101fps60 | 01_01 | 60 | 55.3-59.7 after loading (31-51 while loading) | x0.98-1.00 | 16.67 ms |

- Game speed is right at 60: the clock follows wall time, as at 30. It falls behind only in
  windows with frames over the engine's own 1 / 15 s clamp, at either setting.
- Screenshots at the same VI frame (4800, ~80 s) are the same scene at 30 and 60 (runs
  fps30base / fps60a).
- Where the dips come from: the renderer's `submit+wait` per copy doubles (0.07 -> 0.15-0.19 ms)
  with GPU time per copy unchanged (0.05-0.07 ms), i.e. waiting behind the other runs. Profile of
  01_01 at 60 (`WRC_PROFILE=80:30`): the game thread is sampled 69 % of the time, and of that
  ~24 % is the limiter's OSYieldThread and ~21 % the DWC thread's yield loop: spare time. The
  frame's own work is ~6.6 ms; the CP thread ~0.24 ms per copy x 28 = ~6.7 ms.
- Not checked yet (needs a live run or a longer scripted run): cutscene / scripted-scene timing,
  movie audio sync, anything that counts frames instead of seconds, long sessions. The skill's
  rule (gate 60 on long runs, hold 30 in cutscenes if they desync) applies if any of it shows.
- To do with the machine otherwise idle: 5-minute runs of both levels at 60 for p99 frame time.

## Internal resolution (2026-11-11, opt-in `WRC_RES_SCALE`)

`WRC_RES_SCALE=n` (1-8) or a display height (`720p` 2x, `1080p` 3x, `1440p` 4x, `4k` 5x: the
448-line picture covers that many lines). The EFB colour / depth images are n x 640 x 528; how
it stays invisible to the game is in docs/GX_RCJP8P.md "Internal resolution and presenting".
`WRC_SHOT_HIRES=N` writes every N-th XFB copy at the internal resolution to
`shots/hires_NNNNNN.png`.

| run (03_01, headless, same shared machine) | EFB | frames/s in gameplay | GPU per copy | submit+wait per copy |
|---|---|---|---|---|
| fps60prof (1x, 60) | 640x528 | 53.5-60.0 | 0.05-0.07 ms | 0.06-0.19 ms |
| res4k60 (`4k`, 60) | 3200x2640 | 48.1-56.4 | 0.33-0.40 ms | 0.36-0.48 ms |
| res3val (`1080p`, 30, validation layer on) | 1920x1584 | 29.6-29.9 | - | - |

- At 5x a frame is ~11 ms of GPU (28 copies x 0.39 ms) with ~half the GPU taken by another
  project. The cost per copy is the copy's own passes at 25x the pixels (each of the ~27 texture
  copies per frame encodes its region once at native and once at internal size); if an idle GPU
  does not hold 60 at `4k`, the first thing to try is making the high-resolution encode + decode
  one pass, or skipping it for copies no draw samples.
- Verified: pictures (runs res4k60, res3val: world, colour grading through the indirect-texture
  pass, HUD, scope zoom with its depth-of-field mask) look right and visibly sharper than the
  native frame of the same run; the native XFB screenshot of the same run is unchanged in layout;
  Vulkan validation at 3x over boot, menus, level and scope zoom: no messages.
- Default path unchanged: `WRC_EFB_GPU_TEX=check` at 1x over boot, menus and 03_01 (run chk1x):
  20,817 decodes and 34,731 tiled copies identical to the CPU path, 0 different. Check mode
  compares decodes at 1x only.

## 4K in the window: where the frame goes, and cheaper scaled copies (2026-11-11)

Visible runs vis4k60 / vis4k60prof (03_01, `WRC_RES_SCALE=4k`, `WRC_FPS=60`,
`WRC_FULLSCREEN=1`; swapchain 3840x2160, mailbox, every frame from the GPU, game clock x1.00):
59-60 fps in the quiet corridor, 41-45 while firing. The frame rate follows one sum, the CP
thread's CPU time per frame plus its wait for the GPU at the frame's two sync points:

| situation | copies per frame | CP CPU | GPU wait | sum | frames/s |
|---|---|---|---|---|---|
| quiet corridor | 28 | 3.9-4.5 ms | 7.3 ms | 11-12 ms | 59.8-59.9 |
| moving | 31-34 | 4.4-5.8 ms | 9-12 ms | 14-18 ms | 52-59 |
| firing | 44-45 | 5.8-8.6 ms | 14.2-14.4 ms | 20-23 ms | 41-45 |

The game thread has spare time there (main loop ~48 % of its samples, much of it the limiter's
yield loop). So the GPU cost of the scaled passes is the limit at 5x; another program
shared the GPU in all of these runs.

Fix: each texture copy ran a scaled encode (27 a frame) and each sampled one a scaled decode
(18 a frame). Now (docs/GX_RCJP8P.md "Internal resolution and presenting"):
- a copy that will be sampled in one texture format is written in one pass (efb_copy_hi.comp:
  encode + decode of that format) straight into the image the draws sample;
- a copy no draw will sample gets no scaled version at all. Whether a copy will be sampled is
  predicted from the last two copies with the same signature (format, flags, source rectangle,
  position among the frame's copies to that address). A short history per address was not
  enough: scratch address 0x103E2A60 gets ~7 full-screen copies a frame and one is sampled.
  A wrong "no" costs that texture one frame at native size (counted as "sampled native");
- the native downsample is reused while no draw or clear changed the EFB.
`WRC_RES_COPY_OPT=0` restores a scaled encode for every copy; `WRC_RES_COPY_DEBUG=1` dumps
the per-address history with the 5-second line, which now counts the routes.

| 03_01 headless, `4k`, 60, same script, back to back | scaled passes per frame | GPU busy per frame | frames/s |
|---|---|---|---|
| `WRC_RES_COPY_OPT=0` (run opt4k_off) | 27 encodes + 18 decodes | 9.8-11.2 ms | 42-54 |
| first version (run opt4k_on) | 17 one-pass + 1 encode + 2 native decodes | 6.4-8.4 ms | 55-60 |
| signature prediction (run opt4k_on4) | 18 one-pass, 0 wasted, 0 sampled native | 8.4-8.7 ms | 54-60 |

The GPU-time column moves by 2 ms between runs with the other program's load (the last two rows
do the same or less work); the pass counts are exact. Verified: pictures at 5x and the scope
zoom at 3x as before (runs opt4k_on4, opt3val); validation layer at 3x (confirmed loaded with
`VK_LOADER_DEBUG=layer`): no messages; during the zoom the downsample is reused (148 of 4,884 in a 5 s window).
Not measured yet: the live firing scene in the window with the change, and a quiet GPU.
Left at 5x: 28 downsamples per frame (25 reads per native pixel) and the draws themselves.

### In the window after the change, and the downsample (2026-11-11)

Visible run vis4k60opt (same settings, firing and scope use): quiet corridor 59.6-59.9
fps (CP CPU + GPU wait 9-12 ms), firing with 43-44 copies per frame 53.6-58.0 fps (15.8-17.5 ms;
before 41-45 fps at 20-23 ms). The prediction holds live: 1-3 textures per 5 s sampled at native
size for a frame. Two windows stayed slow (37.7 and 46.8 fps): they are the **scope zoom**, not
texture uploads: 1.0-1.8 extra mid-frame GPU waits per frame ("sampled": a draw reads a texture
over a pending copy the GPU path cannot serve; depth copies go through guest memory), each
draining the GPU at 5x.

Texture cache cost, now in the 5-second line ("textures per frame"): 03_01 walking and firing
hashes 140-180 textures (3-4 MB) in 0.35-0.46 ms per frame and uploads almost none: not a
limit.

Downsample: efb_down_lin.comp takes the s x s mean with linear taps on texel boundaries (5x:
9 taps instead of 25 reads; result within one 8-bit step of the exact shader). Default;
`WRC_RES_DOWN=exact` keeps efb_down.comp. Static corridor, 4k, 60, alternating runs, best
5-second window of GPU busy per frame (the minimum is least affected by the other program's
load): exact 9.0 / 9.5 ms, linear 7.3 / 8.1 ms (runs ab_exact1/2, ab_lin1/2). Pictures at 5x,
the guest-memory XFB frame and the scope zoom at 3x as before; validation at 3x: no messages.

### Early submits (2026-11-11)

The GPU used to start a segment's work only at the next sync point: the CP thread recorded
everything, submitted, and waited, so its CPU time and the GPU time added up. Now the open
command buffer is submitted without waiting after every texture copy and every 48 draws
(a ring of 128 command buffers; the flush at a sync point submits the rest and waits for all of
them, then the rings are reset as before). The CP thread still waits at the sync points; a
completion thread (item 1 below) is not needed for this gain. `WRC_EARLY_SUBMIT=0`: the old
behaviour. The 5-second line counts the early submits; "GPU" is now the sum over the command
buffers.

| 03_01 static corridor, `4k`, 60, alternating runs (GPU more loaded by the other program than before) | CP CPU + GPU wait per frame, mean (best) | frames/s, mean |
|---|---|---|
| `WRC_EARLY_SUBMIT=0` (runs es_off1 / es_off2) | 18.4 (14.0) / 20.1 (19.6) ms | 48.5 / 45.1 |
| early submits (runs es_on1 / es_on2) | 14.5 (10.4) / 14.1 (10.6) ms | 55.8 / 55.5 |

Verified: `WRC_EFB_GPU_TEX=check` at 1x (run es_chk): 23,642 decodes and 38,805 tiled copies
identical to the CPU path; validation at 3x and 60 fps (run es_val): no messages, 60.0 fps;
picture at 5x as before. ~14 early submits per XFB copy in the corridor. Not run in the window
yet.

### In the window with early submits, and depth copies on the GPU (2026-11-11)

Visible run vis4k60es (4k, 60, fullscreen; the first run with no other program on the
GPU): corridor 59.9-60.0 fps (CP CPU + GPU wait 9 ms), firing without the scope 59.8-59.9 fps
with 35-43 copies per frame. Every slow window was the scope: zoomed 54.7-55.9 fps, zoomed and
firing 41.1-42.7 fps, with 2 "sampled" GPU waits per frame and a 0.76 MB texture upload per
frame (the depth copy read back, written to guest memory and uploaded again as a texture).

Fix: depth copies take the GPU path like colour copies. efb_encode_z.comp reads the depth
buffer (at an internal resolution above 1x the centre pixel of each block) and writes the
encoded texels the CPU path would write; tiling to guest memory and the decode for draws are
the shared passes, and the copy is sampled at native size. `WRC_DEPTH_GPU=0`: through guest
memory as before. A first version added 0.5 to the float product before truncating: above
2^23 that rounds to even and made every second low byte one too high (check mode caught it:
567 copies); the rounding is now done on the fraction.

Verified headless with the scope held (03_01): `WRC_EFB_GPU_TEX=check` at 1x (run z_chk3):
30,084 decodes and 46,031 tiled copies identical to the CPU path, depth copies included;
4k / 60 (runs z_off, z_on2): sampled waits per frame 2 -> 0, texture time per copy
0.27-0.32 -> 0.02 ms, 2 waits per frame in total; picture of the zoom at 5x as before (focus
wall sharp, near pipe soft); validation at 3x (run z_val2): no messages. Frame rates of those
runs (51-58 fps) had the other program on the GPU again.

Visible run vis4k60z (4k, 60, fullscreen, quiet GPU) with the depth path: no "sampled"
wait in the whole run, 2.5-3 depth copies per zoomed frame on the GPU, texture uploads ~0.
Outside the scope 59.5-60.0 fps, also with 3.5-6 sync waits per frame (firing). The two
5-second windows spent zoomed still dropped: 46.3 and 48.8 fps (the comparable windows of
vis4k60es: 41.1-42.7), game clock x0.998-1.000 of wall time. Those windows have 41-48 copies
and 4-5.3 draw-done / token waits per frame with ~1150 draws; submit+wait is 0.20-0.27 ms per
copy (8-11 ms per frame), the rest of the CP's time is unchanged. So what is left in the zoom
is the waits at the game's own sync points while the frame is heavy (whether the player fired in
those windows is not known from the log; the sync count suggests it). The "sampled native"
count equals the depth copies there: they are the depth copies, sampled at native size by
design.

Open, in order of expected gain at 4K:
1. The CP thread still waits for the GPU at every sync point (XFB copy, draw done / token: 2 per
   frame in the corridor, 4-6 when firing). With early submits the GPU already works while the
   CP records, so what a completion thread (write copies back, raise the PE interrupts) would
   add is the CP parsing ahead during those waits: only useful if the game queues commands
   past its own draw-done waits. Measure first. Run vis4k60z points here: the zoomed frames are
   the ones with 4-5 sync waits and the only ones under 60.
   Measured (`WRC_WAIT_PROBE=1`: a second 5-second line with, per kind of wait, count and ms
   per frame, how often the CP had unparsed FIFO bytes at the wait and how often the game
   wrote more during it; run wprobe, headless, 4k, 60, another GPU program also running):
   - Not zoomed: one token wait per frame, 1.5 ms; the CP has 12-15 KB still to parse and the
     game writes ~10 KB more meanwhile. A completion thread would overlap up to those 1.5 ms.
   - Scope zoom: the token is replaced by one draw done per frame, 4.4-5.5 ms (max 8.7), with
     nothing to parse and nothing written in any of ~1,700 waits: the game sleeps in
     GXDrawDone until the GPU has drawn the scene (it then reads the depth copy for the
     autofocus). No thread arrangement removes that wait; only less GPU time before it does.
   - The XFB wait (2.5-2.9 ms) has ~150 bytes behind it: end of frame, nothing to overlap.
   So a completion thread is not the fix for the zoom. Not reproduced headless: the live run's
   windows with 4-6 sync waits per frame (vis4k60z, held 60 unzoomed, 46-49 zoomed; holding B in
   the pad script did not raise the count). Their kind is unknown: run the next visible test
   with the probe on.
   Visible run vis4k60p with the probe (4k, 60, fullscreen) answers it: the extra waits
   while firing are **tokens**, 3.5-5.7 per frame, 5-9.6 ms per frame in total, and at every
   one of them the CP has 19-28 KB still to parse while the game writes ~30 KB more during
   about half of them: the game does not wait for these. Frame rates there: firing 47.7-57.6
   fps (lower than vis4k60z's 60; other load not ruled out), zoomed and firing 37-45 fps with
   token waits 7-9.6 ms plus the draw done 2.9-3.9 ms. Zoom alone (33-37 s): 58.7 fps.
   So a completion thread is worth building for the token waits: the CP records on, a second
   thread waits for the GPU, writes that token's copies to guest memory and raises the
   interrupt. Expected: up to the token wait time per frame when firing; the zoom's draw done
   stays.
   **Built (2026-11-11), `WRC_COMPLETION=0` = the waiting path.** At a token with copies
   pending the CP submits what is recorded with a fence and hands copies + token to the
   completion thread (renderer.cpp, defer_token / completion_thread); that thread waits for the
   fence, writes the copies to guest memory and then delivers the token to the PE. Order is
   kept: batches are served first in first out, later tokens queue behind an open batch, and
   the draw done, every flush and a texture lookup over a copy in flight drain the queue
   first; the readback ring is not reused while a batch is open; copy-texture bookkeeping
   stays on the CP thread (taken over at the drain).
   Headless, 4k / 60, corridor then scope held. Another GPU program came and went
   during these runs; its load shows as GPU time per copy 0.30 instead of 0.24-0.25 ms (zoom:
   0.50 instead of 0.38), so only runs with the same GPU time per copy are compared:
   | | corridor, quiet GPU | corridor, loaded GPU | zoom, quiet | zoom, loaded |
   |---|---|---|---|---|
   | waiting path | 56.7-58.7 fps, submit+wait 0.15 ms per copy (c_off2) | 48-57 fps, 0.30 ms (q_off1/2) | 57-59.7 (c_off2/3) | 35-39 (q_off1/2) |
   | completion thread | 59.6-60.0 fps, 0.07-0.08 ms (q_on1) | 50-56 fps, 0.05-0.17 ms (q_on2) | 56-58.5 (q_on1) | 34-39 (q_on2) |
   GPU waits per frame 2 -> 1 in the corridor; the token interrupt arrives 1.6-1.7 ms after
   the token is parsed (max 4.6). The zoom is unchanged as predicted (draw done). A first
   comparison that looked like a regression in the zoom (38-46 against 57-60 fps) was that
   load: a run with `WRC_COMPLETION=0` under it was as slow, and the game-thread profiles of
   both were the same.
   Checks: compare mode (`WRC_EFB_GPU_TEX=check`, run c_chk) 33,166 decodes and 50,630 tiled
   copies identical, but only 4 tokens took the new path there (check mode resolves every
   copy at once), so it covers the shared copy-out code, not the hand-over; validation at 3x
   (c_val, 3,908 tokens through the thread): no messages. Not run in the window yet, and the
   firing case with 3.5-5.7 token waits per frame only occurs there.
2. (done, above) Depth copies on the GPU path.
3. Not measured: a quiet GPU. Every number here has another program on the same GPU.

## The wait at the frame's XFB copy, and frames in flight (2026-11-14, opt-in `WRC_FRAME_DEFER=1`)

Starting point (branch rt-reflections, docs/GX_RCJP8P.md, the entries after live run visrefl6):
04_01's lobby with the two agents drops below 60 fps at 4K with every effect off, the GPU does
12-13 ms of work per frame there, and the CP thread waits 2-4 ms for it at each frame's XFB
copy ("GPU waits per XFB copy 1.00"). Could the thread record the next frame meanwhile?

### What the wait is for

`on_efb_copy` -> `resolve_all` / `flush` at the XFB copy submits the rest of the frame, waits
for all of it, and then on the CP thread:
- writes the texture copies still pending to guest memory (12 of the lobby frame's 43; the
  others went out with the frame's tokens), so the CPU sees them;
- converts the XFB picture from the readback to YUYV in guest memory (`write_xfb`). Readers:
  VI scanout for headless screenshots, the GDI window and the presenter's fall-back frame. The
  swapchain presenter does not need it: its slot is filled by a copy on the same queue, which
  the GPU orders by itself;
- resets what the frame recorded into, to use it again from the start: the vertex / index / XF /
  BP / upload rings, the readback ring and the 128 command buffers. This is the one thing the
  renderer itself needs the GPU to be finished for;
- book-keeping: GPU timestamps, ray tracing's scene buffers (`rt::collect`), the picture for
  `WRC_SHOT_HIRES`, the replay tool's picture hook, the dark-frame trigger.

### Why deferring that alone gains nothing

The game does not go on while the CP waits, so there is nothing to record. Measured in the lobby
(headless, 4K / 60, runs defer-base-*):
- `WRC_WAIT_PROBE=1`: at the XFB wait the CP has ~135 bytes left to parse and the game wrote
  more during 1-7 of ~290 waits per 5 s.
- A log of the frame's sync commands (temporary) shows why: **50 bytes after the XFB copy the
  game sends a draw done** (GXDrawDone, 0x8016B3B0) and sleeps until the PE finish interrupt,
  every frame; the next frame's first token follows 173 bytes later. In between, each frame
  sends tokens 0-8, numbered from 0 again in every frame.
- The engine times its own frame (main loop 0x8005E548: microseconds since the frame's start
  at 0x80624AB4 / AB8 / ABC / AC0 / AC4, whole frame at 0x80624C6C, frame counter 0x8074D814).
  A temporary probe of these words: the game thread's own work is ~13.3 ms per frame (render
  11.8, update 1.5) and its end-of-frame section, which is that draw done, takes 2.5-2.9 ms
  while the frame holds 60 and 4.6-5.4 ms in the slow stretch (whole frame 18.1-18.9 ms).
- New in the probe line: the CP thread has nothing to parse for only 0.9-1.5 ms per frame
  there, and the game waits for FIFO space 0.02-0.04 ms.

So the frame is not "the sum of the CP thread's times": it is the game thread's 13.3 ms plus
the time from its last command until the GPU has drawn the frame (the CP catching up, then the
GPU's rest). A CP that hands the frame to a second thread instead of waiting would reach the
draw done sooner and then wait there, as the contract says: "the GPU is done".

### What the switch does

`WRC_FRAME_DEFER=1` (renderer.cpp, `Vk::defer`) gives up a part of that contract:
- At the XFB copy the frame's last command buffer goes out with a fence, and the pending
  texture copies and the XFB go to the completion thread, which writes them to guest memory when
  the fence signals (`frame_handover`). The presenter's slot is published at once.
- **The draw done that ends the frame is answered without waiting for the frame's last part**
  (the draw done that directly follows a handed-over XFB copy; any other one waits as before).
  The game starts its next frame while the GPU finishes the tail of this one, and the frame's
  trailing copies and its XFB reach guest memory 2-4 ms after the game was told the GPU is done.
- One frame is in flight at most. The rings, the readback ring, the command buffers and their
  timestamp queries have two halves; a frame records into one, and the next hand-over first
  waits until the frame before has left the other one ("waited for the frame before" in the
  5-second line: 0 times in every run so far). Each half has the old size (+232 MB of
  host-visible memory when on). Every other wait (`flush`: a draw done in mid-frame, a texture
  over a copy the GPU path cannot serve, a full ring) still ends with nothing in flight.
- Ray tracing's scene buffers are written by the CPU when a pass is recorded, so the frame in
  flight is waited for before the next frame's first pass (it has always left by then).

**Tokens must not cross the frame boundary.** The first version answered the draw done at once
and hung 4-5 s into the level (runs defer-on1, defer-on-stall*): the picture stopped, the game
thread spun in its dynamic-geometry allocator (0x800F191C: while the slot is busy, GXFlush,
GXReadDrawSync, 0x80112D6C) and filled the FIFO with flush padding. The engine releases that
memory by token and **compares token values** (0x80112D6C runs the callbacks of every token up
to the one read): a token of frame N delivered after the game has started frame N + 1 looks
like "everything up to 8 of this frame is drawn", releases slots still in use and leaves the
counter past the tokens that then really arrive. Now the frame-end draw done is answered only
after the frame's own tokens (the GPU has reached the last of them: 0.0-0.9 ms in the runs),
and a token that finds only the handed-over frame in flight and has no copies of its own is
answered at once, as before the change. A later token with copies waits for its fence, which
the GPU signals after the frame in flight anyway.

What the game can notice, and what was done about it:
- A CPU read of one of the frame's trailing texture copies straight after the frame-end draw
  done would see the copy of the frame before. Not seen in any run; the one known reader, the
  scope's autofocus, reads its depth copy after a draw done in mid-frame, which waits in full.
  This is the reason the switch is opt-in.
- The guest-memory XFB is written a few ms after the game flips to it. Its readers ask the
  renderer to finish first (`renderer_xfb_settle` before a screenshot, a GDI frame or the
  presenter's fall-back frame); with the swapchain presenter nobody reads it.
- `WRC_SHOT_HIRES` frames and the dark-frame trigger (`WRC_CAPTURE_DARK`) read the picture on
  the CP thread: those frames take the waiting path. `gxreplay`'s picture hook runs on the
  completion thread instead.
- `WRC_EFB_GPU_TEX=0` / `=check` and `WRC_COMPLETION=0`: the switch is ignored (logged).
- Frame captures record guest memory when the commands read it: a capture made with the switch
  on can hold the frame before's bytes for a copy that is sampled across frames. Capture with
  the switch off.
- When the GPU is the limit, one more frame is queued in front of it (latency, not rate).

### Measured

Headless, Release, 4K (5x) / 60, overlay start, A every 3 s from 10 s, 80 s per run, off and on
alternating back to back, no other game on the GPU at the start or end
of any run (runs dm-*, 2026-11-14 21:20-21:47). Frames per second in the 5-second windows from
45 s on; the runs do not reach the lobby's heaviest view at the same second.

| 04_01 | switch | windows 45-75 s | heaviest window (44 copies per frame) |
|---|---|---|---|
| effects off | off (3 runs) | 59.4 58.9 56.4 51.9 55.9 59.9 60.0 / 59.4 58.9 59.0 53.1 52.6 59.9 60.0 / 59.4 59.0 58.9 55.4 52.0 58.5 60.0 | 51.9-53.1 fps at 12.2-12.8 ms GPU |
| effects off | on (3 runs) | 59.5 59.9 59.9 60.0 60.0 60.0 60.0 / 59.7 59.9 59.9 58.0 59.8 60.1 59.9 / 59.7 59.9 59.9 60.0 60.1 60.0 60.0 | 59.8-60.0 fps at 12.3-12.6 ms GPU |
| AO + bounce + shadows | off (2 runs) | 57.9 55.9 53.9 59.9 60.0 59.9 60.0 / 58.0 56.1 56.3 53.7 49.1 48.6 56.3 | 48.6-49.1 fps at 14.5-15.0 ms GPU |
| AO + bounce + shadows | on (2 runs) | 59.8 59.9 59.8 59.8 59.3 60.1 60.0 / 59.8 59.9 60.0 59.9 59.3 59.0 60.1 | 59.0-59.3 fps at 14.5-14.9 ms GPU |

The CP thread per frame in the heaviest window (per-copy figure x copies per frame, effects off):

| | textures | vertices | record | submit + wait | copy-out | sum | GPU waits per XFB copy |
|---|---|---|---|---|---|---|---|
| off | 0.9 | 5.2-5.3 | 3.1 | 3.1-4.0 | 0.9 | 13.1-14.1 ms | 1.00 |
| on | 0.9 | 5.2-5.3 | 3.0-3.1 | 0.0 | 0.0 | 9.1-9.2 ms | 0.00 |

With the three effects: off 0.9 / 5.3 / 4.4 / 4.8 / 0.9 = 16.3 ms, on 0.9 / 5.3 / 4.4 / 0.9 /
0.0 = 11.4 ms (the 0.9 ms left is the frame-end draw done waiting for the frame's last token).
The copy-out is not gone: the completion thread does it.

| other scenes | switch | fps | CP sum per frame | notes |
|---|---|---|---|---|
| 03_01 corridor | off / on | 59.9-60.0 / 59.9-60.0 | 7.3-7.8 / 3.9-4.5 ms | already at the cap; GPU 7.0-7.3 ms |
| 03_01, scope held (d-pad down from 55 s) | off / on | 57.2-57.4 / 59.9-60.0 | 14.5 / 10.6 ms | the draw done in mid-frame still waits (5.9 ms per frame); GPU 13.5 ms |
| 01_01, three effects (two world passes) | off / on | 59.9-60.0 / 59.9-60.0 | 7.8-10.7 / 4.3-7.8 ms | GPU 11.0-12.5 ms |

- The game's own end-of-frame section (the temporary probe, runs defer-base-phases /
  defer-on2): 2.5-5.4 ms -> 0.08-0.2 ms in the lobby, about 1 ms in a scene whose last token
  comes late in the frame; the whole frame 18.1-18.9 ms -> 16.68 ms.
- "Waited for the frame before": 0 times in the 04_01 and 03_01 runs, once in 01_01, twice in
  the menus. The frame-end draw done waits 0.0-0.9 ms for the frame's tokens (up to 1.9 ms in a
  light scene with the effects).
- What is left is the GPU: the frame holds 59-60 up to 14.9 ms of GPU work per frame; a scene
  above 16.7 ms would follow the GPU, one frame behind.
- One window of run dm-0401-on2 read 58.0 fps with nothing unusual in its figures; not
  explained.
- In the window (visible run visdefer1, 04_01, 4K / 60 fullscreen, AO + bounce + shadows, a
  person playing for 194 s, scope used): 58.6-60.0 fps rendered in every 5-second window, median
  59.9, at up to 13.3 ms of GPU work per frame and 44-48 copies per frame in the heaviest
  windows; GPU waits per XFB copy 0.00 outside the scope. Live verdict: "All stable. FPS at
  around 58." For comparison, not a clean pair (other route, reflections on): run visrefl7
  without the switch, 48.7-60.0, median 58.6, 21 of 54 windows below 58.
- **The screen gets fewer frames than are rendered, with or without the switch.** The
  presenter's own count in visdefer1 is 55.2-58.0 frames per second (median 57.4) against 59.9
  rendered; livebodies3 without the switch: median 57.4 against 59.8; visrefl7: 56.4 against
  58.6. So about 2.5 frames per second never reach the screen (the present thread shows the
  newest slot at each VI retrace and waits for its own blit). It is what an on-screen counter
  shows as "58"; see "Frames that never reach the screen" below.

### Verified

- **Off is the old renderer.** `gxreplay` of six captures (01_01, 02_01 twice, 04_01, the
  lobby frame of visrefl6, 05_01; copies in logs/runs/defer-replay), a build of 7af274b against
  the new build with the switch unset: the PNGs are byte-identical at 1x and at 4K with AO +
  bounce + shadows.
- **On draws the same picture.** The same captures for 8 frames in one renderer (`--bench 7`,
  `WRC_XFB_HASH=1`), so that frames alternate between the two halves and each is in flight
  while the next is recorded: every frame's hash equals the switch off at 1x (4 frames), at 4K
  and at 4K with the three effects. Single-frame replays with the switch on write the same PNG
  as the reference build (the picture then goes through the completion thread).
- Validation layer (seen loaded with `VK_LOADER_DEBUG=layer`), switch on: three captures at
  1080p with the three effects, 5 frames each: no messages. In the game (run dm-val-on, 04_01
  at 1080p, three effects, 70 s, record time 3.4 -> 13.4 ms per frame under the layer): none.
- In the game at 1x (04_01, a hash of every XFB copy; runs defer-pic-off, -off2, -on): the
  first 1,132 pictures are identical. Then an intro movie runs one copy apart (30 fps pictures
  on 60 fps copies: one picture shown once instead of twice), and 660 of the on run's next 687
  pictures also occur in an off run. Two runs with the switch off are identical up to copy
  1,819 and share almost nothing after it: gameplay is not repeatable to the picture, so later
  frames cannot be compared this way. Screenshots of the on run (briefing screen, lobby) look
  right.
- The trailing copies whose write-back is late are, in the lobby frame, the bloom chain: after
  the scene a 640x448 copy, then 320x224, 160x112, 80x56, 40x28 and back up, each sampled by
  the draw that follows (`gxreplay --list`); the HUD and the XFB copy come after. Nothing the
  CPU has a reason to read.
- The scope with the switch on (run dm-0301scope-on1): the autofocus still gets its depth copy
  (one draw done per frame in mid-frame, counted as a sync wait), and the screenshot at VI
  frame 4200 (zoomed, focus wall sharp, pipe soft) is byte-identical to the switch off.
- No hang and the same error lines as without the switch in the 12 runs with the final logic
  (04_01 eight, among them the validation run and the 1x picture run; 03_01 three; 01_01 one;
  58-80 s each). Not covered: other levels, a fight, a level change, movies beyond the intro,
  and anything in the window.

Tools added on the way: `WRC_PROFILE_THREAD=cp` on main (from rt-reflections) with a guard for
stack walks through driver frames (the first CP profile crashed the run); `WRC_WAIT_PROBE=1`
also prints the CP thread's time without commands and the game's wait for FIFO space per frame;
`WRC_XFB_HASH=1` logs a hash of every XFB copy's pixels (same picture = same hash, in the game
and in `gxreplay --bench`, which is on main now too).

## Frames that never reach the screen (2026-11-14)

In the window the swapchain presenter shows a frame when VI scans its XFB out, at a VI retrace
(swapchain.cpp). Visible runs at 60 fps: 59.8-59.9 frames rendered per second, 57.4 shown
(visdefer1, livebodies3), with or without `WRC_FRAME_DEFER`.

**The emulated VI retrace ran at 59.0 Hz, not 59.94.** Counted from the screenshots taken
every 300 VI frames: 58.9-59.0 retraces per second in visible and headless runs alike
(visdefer1: 10,800 retraces in 183.1 s). Cause: the device ticks (os/interrupts.cpp
`run_ticks`) re-armed each tick one period after it *ran*, so every retrace's lateness (the
next safe point of the game thread, ~0.27 ms on average) was added to the period. At 59.0
retraces for 59.9 frames one frame a second has no retrace of its own; the game is not locked
to the retrace at its 60 fps setting (its limiter runs on OSGetTime).

Fixed for the VI tick: it is "steady" now, due one period after it was *due*; retraces missed
in a stall are dropped, not made up in a burst. The other ticks (AI, DSP, Bluetooth, IPC) are
as before. `WRC_VI_STEADY=0` restores the old timing.

| headless, same script | VI retraces per s | game clock | fps | audio |
|---|---|---|---|---|
| 04_01, 4K / 60, old timing (vi-old) | 58.96 | x0.998-1.003 | 57.0-60.0 | 0 underruns, 0 played twice |
| 04_01, 4K / 60, steady (vi-new) | 59.94 | x0.998-1.002 | 52.4-60.0 (the lobby, switch off) | the same |
| boot to 04_01 at 1x / 30, old timing (vi30-old) | 58.94 | x0.999-1.000 | 29.9-30.0 | the same |
| boot to 04_01 at 1x / 30, steady (vi30-new) | 59.83 (a stall at the level load dropped retraces) | x0.993-1.006 | 29.4-30.0 | the same |

What the retrace rate changes for the game: the VI interrupt and everything the SDK does in
it come 1.6 % more often, as on the console. Movies follow their audio and the engine's
frames its own limiter, so neither changed in these runs; not checked: anything that counts
retraces over a long time, and the feel in the window.

The presenter's 5-second line now counts retraces, copies published, copies never shown,
wake-ups without a new copy and the time per present.

**Seen live (run visvi1, 2026-11-14, 04_01, 4K / 60 fullscreen, AO + bounce + shadows,
frames in flight, 240 s):** retraces 59.94 per second (screenshots) and 59.8-60.2 in every
window of the presenter's count; game clock x0.997-1.002. Frames shown per second from 40 s on:
median 59.0, mean 57.9 (visdefer1 with the old timing: median 57.4, mean 57.3); rendered: median
59.9 in both. From 30 s on, 12,448 copies were published, 11,962 shown and 804 never shown,
with 629 retraces that found no new copy: the rest of the gap is **two copies landing in one
retrace interval and none in the next**, i.e. the copies' timing jitters around the retrace,
not a slow present (0.3-4.4 ms per present). Windows with every frame shown alternate with
windows that lose 20-146 (the worst at the level start, 30-35 s: 36-39 shown of 60).

The display here runs at 239 Hz, so the retrace is the only thing between a frame and the
screen. `WRC_PRESENT_AT_COPY=1` (opt-in, swapchain.cpp): while VI shows a picture the GPU made,
the present thread shows the newest copy as soon as it is published instead of at the next
retrace; never an older frame after a newer one; a VI picture the CPU drew (no copy went to
that XFB) still comes from guest memory at the retrace, as before. The frame then reaches the
screen up to one retrace earlier than VI would flip to it. In this mode "wake-ups without a new
copy" also counts every retrace (they no longer present).

**Seen live (run visatcopy1, 2026-11-14, same settings plus `WRC_PRESENT_AT_COPY=1`, 240 s):**
every copy published was shown, in every 5-second window (0 never shown in the whole run).
From 40 s on, frames per second:

| run | retrace | presenting | shown: median / mean / lowest | rendered: median / mean |
|---|---|---|---|---|
| visdefer1 | 59.0 Hz (old) | at the retrace | 57.4 / 57.3 / 55.2 | 59.9 / 59.7 |
| visvi1 | 59.94 Hz | at the retrace | 59.0 / 57.9 / 51.0 | 59.9 / 59.2 |
| visatcopy1 | 59.94 Hz | at the copy | 59.8 / 59.5 / 55.6 | 59.8 / 59.5 |

The windows below 59 in visatcopy1 are windows where the game rendered fewer (56.3-58.8), not
lost frames. 1.3-5.1 ms per present, game clock x0.997-1.003, no error beyond the usual
thread dump at the time limit. Not covered: frames the CPU draws (no movie played after the
start in these runs: 0 guest-memory frames), the 1x GDI window, and a verdict on the
feel. The verdict on visatcopy1: "Smooth, keep it". Both `WRC_FRAME_DEFER` and
`WRC_PRESENT_AT_COPY` are PC defaults in windowed runs since then (launcher/main.cpp
`apply_pc_defaults`; `=0` turns each off); headless runs keep them off, so automated runs stay
comparable with the ones above.

Movies with both on (run visrefl8, 2ede80e, another session): the logos and LevelIntro04.bik
(24-95 s) played to the end with sound; every frame was shown (299-300 per 5 s, 0 never shown)
and none came from guest memory. The game's Bink frames are drawn by the GPU and copied to the
XFB like any other frame, so the "frames the CPU draws" path above is not what movies use.

What limits the frame with both defaults on (visible run visrefl9, another session, 2026-11-15,
04_01 for 270 s, 4K / 60 fullscreen, all four ray-traced effects including reflections):
median 59.8 fps, 11 of 52 windows below 58, 0 frames never shown. The slow windows are of two
kinds now, and neither is the XFB wait:
- **GPU:** the pause menu (86-91 s, 48 fps, 16.8-17.2 ms GPU per frame) and two windows at
  236-241 s (51-55 fps, 14.2-16.7 ms GPU); the CP thread's "wait" there is the frame before
  still on the GPU.
- **CP thread:** a firefight in a reading room with bookcases (271-276 s, 46-52 fps, 57 copies
  per frame, vertices 6.3 + record 6.3 ms per frame, 175k triangles in the ray-traced scene,
  GPU 14.3-14.9 ms). Vertex loading and recording (with ray tracing's scene build) are the next
  CPU cost to cut.

## Test start points

`WRC_OVERLAY=<dir>`: files in `<dir>` replace extracted files of the same path and size
(runtime/ios/disc.cpp). `userdata/overlay/level03_01/CDGame.txt` is the game's own dev config
with `LOAD_TO_START_LEVEL ON` (START_LEVEL 03_01): with A pressed every 3 s from 10 s the game
skips the menus into the level at ~45 s. The overlay folder is under git-ignored userdata (it is
a copy of a disc file); recreate it with a 3-byte edit "OFF" -> "ON " of that line.

- Not every level works with LOAD_TO_START_LEVEL: 01_02 loads to a black world with only the
  HUD (no weapon, ammo 000), also with WRC_CP_THREAD=0 and WRC_EFB_GPU_TEX=0 (run l0102old), so
  it is the start path, not the renderer. For any level, `userdata/overlay/levelselect/` sets
  `LEVEL_SELECT ON` and `LOAD_TO_START_LEVEL OFF` (same file size): the main menu then has
  "Debug Level Select".

## The command thread's vertex loader, and what limits the 04_01 lobby (2026-12-24)

After a player report (RTX 5080, 4K, ray tracing off: median 57.8 fps in levels, lowest 5 s 48.1).
Profile of the command thread in the 04_01 lobby, 4K / 60, ray tracing off (run cpprof,
`WRC_PROFILE_THREAD=cp`): 34 % in `load_vertices` (with `comp` and `fetch` as real calls), 7.6 % in
`build_indices`, about 12 % in the Vulkan driver.

- The Release preset is RelWithDebInfo, i.e. `/Ob1`: only functions marked `inline` are inlined.
  The hot sources now have `/Ob2`. The guest code and the other runtime sources still have `/Ob1`.
- The loader decodes one attribute at a time over the whole draw, type and format chosen once;
  `build_indices` sizes its array once. 28.2 -> 9.1 ns per vertex; 200,000 random format / data
  cases (3.9 million vertices) byte-identical to the old loader; replay of a lobby frame has the
  same picture hashes at 1x, 4K, and 4K with all four ray-traced effects.

In the game: vertices 0.17 -> 0.06 ms per copy, record 0.10 -> 0.06. **The lobby's frame rate did
not change measurably** (one core group, alternating builds, last three 5-second windows of two
runs each: old 49.6, new 51.5 fps on average; windows 47.5-52.4 and 47.9-56.5). The game thread is
the limit there: its profile (run gameprof) has no idle time, neither the frame limiter nor a wait
for the GPU. Largest parts, inclusive: interrupt delivery at safe points 31 % (guest handlers
included; the decrementer handler alone 15 %), gather-pipe writes 10 %, and many small float / psq helpers that are not
inlined. That is the next thing to work on for this scene.

Ray tracing (AO + bounce + shadows) on or off made no difference there either (runs zoomrt0 / 1:
44.9-47.6 off, 45.1-51.4 on). It is off by default since 2026-12-24 for the sake of slower GPUs
(not measured). Runs of one build differ by 10 fps and more on the test PC (two core groups): pin
the run to one group for A/Bs, and leave `WRC_WAIT_PROBE` off.

## The game thread: safe points, timers, float helpers (2026-12-24)

Same scene (04_01 lobby, 4K / 60). What the counters and profiles (runs irqcount, gameprof2,
dechist) showed, and what changed:

- **Safe points: 385,000 -> about 4,000 per second**, for ~2,700 interrupts per second. With
  interrupts disabled and one waiting, every loop back-edge redid the whole safe point (clock read
  twice, ticks, interrupt lines). The pending flag now says "nothing new" (docs/RUNTIME.md).
- Delivery copied the CPU state twice including the 16 KB shadow return stack; now registers only.
- 14,000 of 18,700 signals to the clock thread were for alarms already due; the guest thread now
  handles those itself.
- `lfs` / `stfs` conversion, `force25`, `fma_single` and float `psq_l` / `psq_st` are inline in
  guest.h, rare cases stay calls. Indirect calls use one table instead of a map and a binary
  search, hardware registers a table per word, the gather pipe writes whole words. The CPU, clock,
  interrupt and thread sources joined `WRC_HOT_SOURCES`.

Checked: PowerPC tests 76,631 vectors, 0 mismatches (Release and Debug); old against new helpers on
random and edge values in all rounding modes, 144 million checks, 0 mismatches (NaN payloads
compared after `fixnan`, as generated code uses them); thread self-test 6 of 6; 01_01, the logo and title movies and a normal
start at 60 fps, game clock x1.00, no audio underruns.

Another program's game was on the GPU during the A/B, so frame rates are not comparable. Measured
instead: samples inside the frame function 0x8005CDE8 per rendered frame. **Old 15.1 and 13.2 ms,
new 8.3, 8.8 and 8.7 ms.** New runs that had the GPU to themselves held 59.9-60.0 fps in every lobby
window (gtwk2new, gtcm2new). An old exe needs its own PDB to be profiled: build it in a worktree.

## Drive reads and GPU load (2026-12-25)

A player report: constant disc read load of 80 %, GPU always at 80 %. Measured headless, 04_01,
60 fps, effects off (runs loadcheck4kb, preload1440, preload1080; `WRC_DISC_TRACE=1`).

**Drive.** In the level the game reads 2-3 pieces of 32 KB per second (0.07 MB/s), all the time,
alternating between `99_98.gcs` and `04_99.gcs` (it looks like streamed sounds). Loading the level:
up to 68 reads and 3.8 MB per second over a 5 s window; a movie: 27 reads, 0.9 MB per second. Every
request went to the file. That is constant, but far too little to explain 80 % by itself: the cause
on the player's PC is not found (candidates to ask about: drive type, memory use / page file,
virus scanner, whether it is 80 % during play or only while loading).

`WRC_PRELOAD=1` (a PC default in windowed runs since live run vispreload1, `=0` off; runtime/ios/disc.cpp) keeps whole level files in RAM: `99_*` (shared,
349 MB) from the start, the chapter's `NN_*` (32-114 MB, `70_*` 167 MB) as soon as the game first
reads one of them; the last two chapters stay. Movies are streamed as before. Files are read from the
drive while they are not loaded, or if less than 1 GB of memory would stay free. Working set +460 MB
in 04_01. Checked: after the level had loaded **0 drive reads** in both runs (2-3 per second
before); 302,479 random reads against the plain files, with chapters loading and being dropped
meanwhile, 0 different. Not measured on a hard disk.
Live run vispreload1 (03_01, 4K / 60 fullscreen, 106 s): "Good"; 0 level file reads from the drive after
loading, 0 audio underruns. A change of chapter has not been seen live.

**GPU.** Busy time is our own timestamps (other programs not included):

| internal resolution | GPU per frame in the level | busy at 60 fps |
|---|---|---|
| 5x (`4k`) | 9.8-15.5 ms | 59-93 % |
| 4x (`1440p`) | 7.6-12.0 ms | 45-72 % |
| 3x (`1080p`) | 5.1-7.2 ms | 31-42 % |

This is an RTX 5080, and `WRC_RES_SCALE=auto` picks 5x on a 4K monitor, so a high load is what the
default asks for; the frame rate is capped, it is not an uncapped loop. The game makes 30-48 EFB
copies per frame, each with passes at the internal resolution. Menus and movies cost 6-14 % at 4K.
A slower card needs a lower resolution; cheaper copies are the lever for all.

## What a frame costs on the GPU, and two cuts (2026-12-25)

`WRC_GPU_PROFILE=1` (dev, for `gxreplay --bench N`, not with `WRC_FRAME_DEFER`) times every kind of
pass. 04_01 lobby (capture cpprof XFB 2100), 4K, effects off, 13.3 ms: **the 42 EFB copies together
1.9 ms** (25 of them are 64 x 64 or smaller; downsampling 0.9, tiling for guest memory 0.65, scaled copies
0.2), the draws 11.4 ms, of them the world pass 7.2 ms for ~860 draws. The world pass still cost 2.6 ms at
1x: a large part was geometry, not pixels.

- **Vertices, indices and XF / BP snapshots in video memory** (`WRC_VRAM_RINGS=0`: as before). The rings
  were in the first host-visible memory type, i.e. system memory: ~21 MB of vertices per frame, and the
  state the shaders read, went over PCIe. Needs resizable BAR (a CPU-visible video heap of 2 GB or
  more); otherwise system memory as before (logged: "vertices and draw state in ...").
- **Pixel shaders specialised per material** (`WRC_SHADER_SPEC=1`, a PC default in windowed runs since live
  run visspec2, `=0` off; `sync`: made at once, for checks). gx_uber.frag reads the state that selects code through SB(): specialisation
  constants in these pipelines, so the driver drops unused stages, fog, indirect texturing and the alpha
  test's discard. Made on two background threads; a draw uses the uber shader until its own
  pipeline is there. 34-70 materials per level; 03_01: 22,868 of 89,133 draws on the uber shader in the
  5 s window of the level start, then 6-38 per window.

04_01 headless, 4K / 60, mean of the windows from 40 s on:

| video memory | specialised | runs | GPU per frame | CP thread, recording |
|---|---|---|---|---|
| no | no | gpuA_old, gpuD_old | 11.0 ms | 1.3 ms |
| yes | no | gpuF_vram | 9.7 ms | 1.8 ms |
| yes | yes | gpuB_new, gpuC_new, gpuE_both | 6.9 ms | 2.1 ms |

So -37 % GPU for +0.7 ms on the CP thread. Pictures at 4K bit-identical with both on and off on five captures
(04_01, two each of 03_01 and 02_01) and on the 04_01 one with all four ray-traced effects; validation at 3x
without and with AO + shadows: no messages. Measured on an RTX 5080 only.

Live run visspec2 (03_01, 4K / 60 fullscreen, over 5 minutes of play): "Good"; 59.0-60.0 fps in every 5 s window
of play, 4.5-10.3 ms GPU per frame, 0 frames never shown, 0 audio underruns. 698 materials by the end,
in bursts when new areas appear (up to 38,599 draws on the uber shader in 5 s) without a drop in those
windows. Single long frames would not show in 5 s averages.

Left, in the same frame with both (profiled): world pass ~4.3 ms, copies ~1.9 ms.

## Paused and idle (2026-12-25)

The GPU load does not grow with time: in live run visspec1 the pause menu took 9.0 ms per frame at 4K
in every 5 s window from 50 s to 721 s, against 5.0 ms just before pausing. **The pause menu itself is the
cost**: the game goes on drawing the whole scene 60 times a second and blurs it with the depth-of-field path
the scope also uses. Captures idletrace XFB 2300 (play) and 3000 (paused), `WRC_GPU_PROFILE=1` at 4K:
world pass the same (2.46 / 2.48 ms); new when paused are the full-screen composite (1.69 ms), two more
full-screen passes (0.49 ms each), the menu, and 11 instead of 6 full-size copies tiled for
guest memory (0.52 against 0.24 ms).

`WRC_IDLE_FPS=20` (or 30; 20 is a PC default in windowed runs, 0 off): after 30 s in the pause menu with nothing pressed or
moved the engine runs at that rate, through the four values its own settings code stores (case 0x61 of
FUN_8008BD5C, code bytes checked first); any input or unpausing brings the old rate back at the next poll
(10 ms). Play and cutscenes are never slowed down.

Run idlelong (03_01, 4K, headless): 60 -> 20 fps 31 s after the last input, GPU busy 54 % -> 17 %, back to
60 fps in the poll that saw the next press 279 s later; game clock x1.00 throughout, no audio underruns.

Live run visidle2 (4K / 60 fullscreen): paused for over 11 minutes, 20 fps from 31 s after the pause, 60 fps at the first
input, no disconnect, 0 underruns.

## The drop in the memorial fight: two threads on one core (2026-12-25)

Live run visidle1 fell to 46-58 fps for 90 s in the fight at the memorial (end of chapter 03). Kept bodies were the
suspect. **They are not the cause**:

- the same run held 59.6 fps on average (lowest 5 s: 56.9) for the 4 minutes before, with 41 bodies in the level;
- headless (level 03_16, `WRC_DEV_PATH` into the fight, 4K / 60) the drop appears with no body or one;
- bodies on / off, two runs each on one build: lowest 5 s 57.8, 56.7 / 57.7, 58.0 fps.
Not measured: a view filled with many bodies (the scripted player dies after ~15 s of the fight).

The fight is heavy on the game thread (drawing the scene 2.7 -> 11.9 ms per frame by the old, biased profile; up to 2,000 draws), so
it shows what decides: **whole runs are fast or slow on the same build**. Slow ones record the same draws in 4.1-4.8 ms
instead of 3.0-3.2. Processor: Ryzen 9 9950X3D2, 2 x 8 cores with SMT. Lowest 5 s window in the fight:

| processors allowed | runs | lowest 5 s, fps | below 55 |
|---|---|---|---|
| all (Windows decides) | 23 | 45.9-58.8 | 10 |
| one half (8 cores, SMT) | 4 | 53.3-57.8 | 1 |
| one per core (masks, or `WRC_ONE_PER_CORE=1`) | 7 | 57.3-58.8 | 0 |

So the likely cause is two busy threads on the two halves of one core. `WRC_ONE_PER_CORE=1` (opt-in, launcher/main.cpp)
gives Windows a CPU-set preference for one logical processor per core; not used without SMT or below 6
cores. The placement itself was not recorded, and slow runs came in clusters, some with another game running; three
interleaved pairs of the final build had no slow run on either side. Seen on this processor only.
Live run visonecore (4K / 60, 03_16 to the end of the mission, setting on): "Looks and performs well"; mostly 58-60 fps with up to
1,980 draws per frame, four 5 s windows lower (56.4, 54.2, 53.9, and 50.9 around a death and checkpoint reload), 0 audio underruns.
One run, so it does not prove the setting; few bodies were kept in it.

**The profiler was biased**: it woke on the system tick that also delivers the guest's 1 ms alarms, so it
showed interrupts as 35-44 % of the game thread. Timed with the time stamp counter they are 2.5 %. Samples now wait a random
0-1 ms more, and the profile says 2.48 %. Interrupt and alarm shares in older profiles in this file are too high.
`WRC_PROFILE_TREE=<function>[,...]` prints what runs below a function.

Two costs removed on the way, both small (no frame rate difference that stands out from the two speeds above):

- The write-gather pipe (every GX command) and its register lookup: 15.7 -> 9.5 % of the game thread. The burst read variables
  the CP thread writes all the time; now each side has its own cache lines, and free FIFO space is remembered.
- An interrupt's return went through the Windows stack unwinder: 10,400 -> 300 cycles, 3,100 times per second (~0.7 % of
  the thread; measured by alternating both ways in one run).

## 1 fps after a checkpoint reload: video memory full (2026-12-25)

Live run visonecore fell to 1.2 fps in chapter 04 (dying, the checkpoint loaded again, the corridor with the red barrier), ~825 ms
of GPU time per frame for only ~270 draws. An effect there copies an object's rectangle on the screen, and
the rectangle has another size in nearly every frame, always at one address. The renderer keeps a copy's images per address
**and size** and never released any: ~35 new sizes per second, ~10 MB each at 5x. Reproduced headless from that save
("Continue Game", 4K / 60): 913 sizes kept after 25 s, the card's memory 5.0 -> 15.1 GB of 16. The run ended there, so the
1 fps itself was not reproduced; a full card pages, which fits the GPU times seen live.

Now the least recently used copies are released (`evict_copies`, renderer.cpp) once they take more than a budget: eight full-screen
copies with their scaled images, 459 MB at 5x (`WRC_COPY_BUDGET_MB` overrides). Never one used in the last 8 frames or with a
copy still to be written to guest memory. Descriptors and sets are used again (4096 texture descriptors would have run out next).
Same scene after: 5.5 GB on the card from start to end, ~50-65 copies kept, 1,169 released, 58.5-60 fps. Three captures replay with
the same pixel hash as before; Vulkan validation clean over the scene with a 100 MB budget. The renderer's 5 s log line has the
counts (`kept: ... copy textures`).
Live run viscopies (4K / 60 fullscreen, 12.7 minutes from that save through chapter 04, one death and reload): no 5 s window below 57 fps,
median 59.9, copies at most 570 MB with 2,258 released, 0 audio underruns. Verdict: "Looked good".

## Broken textures and lighting after half an hour: the texture table was full (2026-12-28)

Player report (v0.2.x, Radeon RX 6600, 1080p, USA disc): "glitches like broken lighting and textures after I died a couple of
times". The player's log has `out of texture descriptors (4096)` at 2,058 s. Textures were kept per guest address, size,
format and palette and never released. Levels and checkpoint reloads put them at other addresses, so the
count only grew: 779 textures after 3.5 minutes, 2,285 after 15, 4,030 at the end. From then on every new texture was drawn as none.

Now the least recently used textures are released (`evict_textures`, renderer.cpp) while more than 2,048 descriptors are in use
(`WRC_TEX_BUDGET`, 0 = never), at most 16 per frame, none used in the last 8 frames (6,000 with reflections on: the kept level
geometry names their descriptors). One needed again is decoded from guest memory again. A full table also releases some at once.
`WRC_TEX_TABLE=<n>` (tests) makes the table smaller. The log's `kept:` part counts the released ones.

Checked headless in 03_01 (60 fps, frames in flight) with a table of 200: never releasing gives the player's error and white
blocks for the HUD; with a budget of 140 the picture is right, 132 released, 59.8-60 fps, Vulkan validation clean. Two captures
replay with the same pixel hash (nothing is released in them). Not checked: a run past 2,048 descriptors with the real table, the
player's own spot, and releasing with reflections on.

## The game thread in the memorial fight (2027-01-01)

Player report (GitHub issue 6, GTX 1650, 8 logical processors at ~3.5 GHz, no log): 20-30 fps with the GPU at 41-47 %, the 20 fps
picture looks like the memorial (end of chapter 03). The game thread has almost no idle time there even on the test PC, so a
slow processor is the likely limit (not reproduced on one). What changed:

- **Registers stay in registers.** Guest stores go through char pointers, so every one made the compiler write back and reload
  the guest registers in `CPU`. Generated functions now take `CPU& __restrict` (`WRC_CPU_PARAM`, guest.h), and the memory base is a
  field of `CPU` instead of a global.
- **GX commands are written inline** where the address is known at compile time (`gather_put`); only every 32nd byte calls anything.
  Before: three calls per write.
- **Native versions** of the loop behind memset (0x80004388) and the 4 x 4 matrix product (0x80149EF8), runtime/cpu/native_fns.cpp,
  the same results bit for bit; rare inputs (NaN results, denormals) go to the recompiled original. Float compares are inline.

Measured with the engine's own frame timer (0x80624AB4: microseconds of drawing the scene, read from outside the process), ~450 frames per
run from 48 s, headless 03_16 at 1080p / 60, rings in system memory, eight cores of one half, nothing else running, same fight
(1,650-1,730 draws per frame), median per run:

| build | scene drawing per frame |
|---|---|
| before | 12.76, 12.61 ms |
| after | 11.56, 11.57 ms |

**About 9 % less.** Both hold 60 fps here. It will not take the player's PC from 20 to 60 fps. Another
project's runs took the PC in between: interrupted runs are not in the table, and a third pair did not get a quiet moment.
Sampling profiles were too noisy for this (0.4-1 ms between runs of one build, more with other programs running); a copied exe
also needs `_NT_SYMBOL_PATH` set to its own PDB, or the profile has no names and its idle share is wrong.

Checked: PowerPC tests 76,631 vectors, 0 mismatches; `conduit --headless --selftest natives` (4 million matrices, 3.6 million
done natively, and 2,400 fills: 0 different from the originals); thread self-test.

What is left is spread over the translated drawing code: no function has more than 3 %.

## Guest code tuned from recorded play (2027-01-01, used by Set Up)

`WRC_PGO=generate` builds guest code that counts what runs; `WRC_PGO=<file.profdata>` lets the compiler lay out and inline by those
counts. `WRC_THINLTO=ON` also optimises across source files at link time. Both are CMake options, empty / off by default. Set Up builds
with the profile (`tools\build.ps1 -Tuned on`), without ThinLTO.

Recorded: 56 s headless each of 03_16, 01_01, 02_01, 03_01, 05_01 and 06_05. 04_01 was left out to see whether it helps play that was
not recorded. Same measure as the section above (median scene drawing per frame, one value per run, quiet PC):

| build | 03_16, 1,650-1,730 draws | 03_16, 1,810-1,940 draws | 04_01 (not recorded) |
|---|---|---|---|
| normal | 11.31, 11.41 ms | 13.40, 13.79 ms | 9.76, 9.26 ms |
| profile | - | 11.55, 12.30 ms | 7.86, 8.69 ms |
| profile + ThinLTO | 8.28, 10.20, 10.15, 9.57 ms | - | 8.48, 8.49 ms |

So about 11-16 % less than the normal build, also where nothing was recorded. The fight goes one of two ways per run, so its columns
are not comparable with each other. Whether ThinLTO adds anything is not clear: no gain over the profile alone in 04_01.

Checked, both variants: PowerPC tests 76,631 vectors, 0 mismatches; `--selftest natives` and `threads`. ThinLTO: 04_01 picture right,
game clock x1.00. Not seen live.

Recipe: configure a build folder of its own (`cmake --preset release -B build/pgogen -DWRC_PGO=generate`), run each level with
`--seconds` (the profile is written when that time is up; closing the window loses it) and `LLVM_PROFILE_FILE=<level>.profraw`,
then `llvm-profdata merge --sparse -o guest.profdata *.profraw`, and configure another folder with `-DWRC_PGO=<absolute path>`.
The recording of these runs is in `gamedata/analysis/pgo/` (ignored). Record again when the generated code or guest.h changes: functions whose
shape changed lose their counts.

**For players** (everybody compiles on their own PC): the recording is committed as `tools/recomp/config/RCJP8P/guest.profdata`
(5 MB, 0.34 MB zipped; function addresses, hashes and counts). After recording again, write it with
`llvm-profdata merge --sparse --write-prev-version`: that gives format 11 instead of 13, same counts, which older compilers
should be able to read (not tried: only clang 22 here). An unreadable recording or a failed tuned build ends in the normal build
(docs/PACKAGING.md, step 5).
