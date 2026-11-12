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
