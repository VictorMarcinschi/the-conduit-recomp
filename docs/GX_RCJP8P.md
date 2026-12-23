# GX in The Conduit (RCJP8P): present, capture, replay

## Scanout (runtime/hw/vi.cpp, runtime/gx/present.cpp)

- VI (YAGCD "VI"): DCR 0x02 enable / non-interlaced bit, VTR 0x00 active lines per field,
  HSW 0x48 width (WPL x 16 pixels) and field-line stride (STD x 32 bytes), TFBL 0x1C / BFBL 0x24
  field bases. The page-offset bit (TFBL bit 28, address >> 5) applies to both fields.
- The game: 640x448 interlaced (224 lines per field), full-frame XFB (bottom field one line after
  the top), double-buffered at 0x00F8F5A0 and 0x0101B5C0, flipped every frame.
- XFB is YUYV 4:2:2, converted with BT.601 limited range. A uniformly green screenshot means YUV
  zeros: nothing wrote the XFB (true until the Phase 6 renderer performs EFB copies).
- Headless screenshots: `WRC_SHOTS=30,300` (VI frames) and / or `WRC_SHOT_EVERY=N` ->
  `<run folder>/shots/frame_N.png`. Without `--headless`, a GDI window shows the latest frame,
  16:9 letterboxed (Phase 6 replaces it with the Vulkan swapchain).

## Command processor (runtime/gx/command_processor.cpp, gx_core.cpp)

- Gather pipe 0xCC008000 -> PI FIFO in 32-byte bursts, PI 0x14 bit 29 = wrapped (this game's
  GX library reads it there); CP FIFO registers 0x20-0x3E; GP link mode; PE 0x0A / 0x0E.
- gx_core.cpp parses every command class, keeps CP / BP / XF state, and reports every memory
  range the commands read: display lists, indexed vertex arrays (min..max index per array),
  indexed XF loads (arrays 12-15, also executed), textures of the TEV stages / indirect stages in
  use (TEX_IMAGE0 format / size, mip chain up to max LOD when mipmapping), TMEM preloads
  (BP 0x63) and TLUT loads (BP 0x65).

## Frame capture and replay

- `WRC_CAPTURE=N[,N...]`, `WRC_CAPTURE_COUNT=k`: captures from right after EFB->XFB copy N-1 to
  copy N into `<run folder>/captures/frame_N.gxcap` (format in runtime/gx/capture.h: start state,
  memory blocks at the moment of use de-duplicated by hash, top-level commands, end state).
- `build\debug\gxreplay.exe frame_N.gxcap [--list]`: runs the capture through gx_core and checks
  the end CP / BP / XF state, draw / vertex / display-list counts and memory coverage against the
  game; `--list` prints one line per draw (primitive, VAT, vertex count and size, VCD, TEV stages,
  texture maps with size / format / address).
- First result (boot cap1, 2026-11-10): frames 2, 3, 100, 101, 400, 401 all `REPLAY MATCHES`.
  Frame 100: 11 draws, a 256x256 RGBA8 quad and CMPR-textured triangles (2D screen, likely the
  health / strap screen), 8 memory blocks, 440 KB.
- Known limits: memory that earlier frames' EFB copies produced (render-to-texture) is captured
  as guest memory holds it; once the renderer keeps copies on the GPU this needs a write-back or a
  capture of the copy results (Phase 6).

## Renderer (Phase 6, runtime/gpu/)

- Vulkan 1.3 (dynamic rendering, synchronization2, descriptor indexing, scalar layout,
  demote-to-helper), the GX state as raw words: XF memory + registers (0x1058 words) and BP +
  konst (0x108 words) snapshots in storage-buffer rings, indexed per draw by push constants.
- AOT uber-shaders (runtime/gpu/shaders, compiled by glslangValidator at build time):
  gx_uber.vert does position / normal matrices (per-vertex or MATINDEX), projection, viewport
  with the BP 0x59 offset, both lighting channels (8 lights, diffuse / spec / spot attenuation),
  texgen with post-transform; gx_uber.frag runs up to 16 TEV stages in integer arithmetic
  (konst, swap tables, compare modes), alpha test, EFB format quantisation. Not yet: indirect
  textures, fog, Z textures, TMEM-preloaded textures (all logged once).
- CPU: vertex loader for every VCD / VAT (runtime/gpu/vertex_loader.cpp) into one host vertex,
  primitives to index lists, texture decoder for all GX formats incl. CMPR and palettes from
  TMEM (texture_decode.cpp), texture cache keyed by address / format / size / levels / palette,
  content re-checked once per frame by hash. Pipelines per (topology class, blend register);
  viewport, scissor, cull, depth test / write / compare are dynamic state.
- EFB 640x528 RGBA8 + D32. EFB copies read back and write guest memory: to the XFB as YUYV
  (BT.601, y scale), to textures in the GX tiled formats (I4 I8 IA4 IA8 RGB565 RGB5A3 RGBA8 and
  the R / G / B / RG / GB / A variants, half scale, intensity), then clear (colour / Z per the
  update masks). Presenting goes through the existing VI path. First version is synchronous:
  each EFB copy submits and waits (headless boot ~20 VI frames/s; the CP / submit thread split of
  recomp-d3d12-backend comes with the performance work).
- `WRC_NO_RENDER=1` parses GX without rendering; `WRC_VK_VALIDATION=1` enables the Khronos
  validation layer (messages in the run's stdout.txt).
- gxreplay renders captures with the same renderer: `<capture>.xfbN.png` per EFB->XFB copy;
  `--detail` lists per draw viewport, projection, channels, TEV stages, texgens and the first
  vertices with their CPU-computed screen positions; `--no-render` skips Vulkan.
- First result (2026-11-10, boot r1): black while loading, white, then the Wii Remote strap
  screen correct (CMPR / RGBA8 textures, TEV, blending, 16:9 layout with pillarbox) at VI frame
  720. Validation run rval2: 0 messages in 40 s.
- Fix 2026-11-10: EFB formats without alpha (RGB8_Z24 here) still blend with the TEV alpha; only
  the stored alpha is absent (alpha write masked, destination alpha = 1). The game's 2D text and
  images take alpha from a second CMPR texture's green channel via swap table 3 (GGGG).
- Headless boot now: loading black, white, strap screen, then the Nunchuk notice, which waits
  (probably for a button: no input layer yet). Speed ~5 EFB->XFB copies / s with the synchronous
  renderer (27 / s without rendering): the submit / wait per copy is the next performance item.
- Open: after the legal screen the game waits for A on a screen that draws only the 256 x 256
  RGBA8 quad every frame starts with (capture blk1 frame 1100): the screen's own picture
  (probably a Bink movie / attract loop) is not drawn. To investigate.
- Gameplay renders (level 03_01, run lvl2): world, lighting, HUD, weapon look right at a glance.
  Logged as not drawn yet: indirect texture stages, depth (Z24) EFB copies.
- Fix 2026-11-10 (live run live0203: the 3D view went black at times while the HUD stayed):
  the game colour-grades every gameplay frame with **indirect texturing**: it copies the frame
  out as R8 and GB8, and a full-screen 8-stage pass uses those as indirect textures whose values
  offset into a 256 x 36 RGBA8 lookup (rows 12-14 change with the game's state). Without
  indirect texturing the lookup was read at its plain coordinates: black whenever those rows
  were dark. Indirect texturing is now in gx_uber.frag (lookups with coordinate scales, IND_CMD
  format / bias / matrices 0-2 and dynamic S / T / wraps / add-previous, offsets in 1/128 texel,
  LOD from the unmodified coordinate). Verified: the live run's inputs replayed headless (pad
  script built from the run log) no longer darken; the earlier dark capture renders.
- Capture triggers: F12 in the window captures the next frame; `WRC_CAPTURE_DARK=1` captures two
  frames when the picture turns black after 30 s of bright frames (3 times per run).
- gxreplay: `--copies` saves every EFB copy as decoded from memory, `--watch ADDR` saves a
  texture at every draw that binds it, `--skip A-B` leaves draws out (bisecting), the listing
  shows EFB copies and indirect registers. When rendering, captured memory over this frame's
  own EFB-copy destinations is not restored (it is the capturing renderer's output).

## Scope zoom depth of field (2026-11-10)

Live test: "the zoomed scope makes the entire image blurry". The zoom (D-pad down) frame (capture
scope2, XFB 1830) builds a focus mask: depth copy Z24X8 (EFB pixel format Z24) -> 0x104FAA80;
draw 760 fills the EFB with C0 (0xCC, 0xCC, 0) and **fog** with a **Z texture** (BP 0xF5 =
Z24X8 replace) taking the copied depth, copied as RG8; draw 761 mixes sharp and blurred frames
with weight clamp((128 - I) * 2) + neighbours' clamp(A - 128), so pixels whose fog brings the
mask to ~128 (the focus distance) stay sharp. A Z8 depth copy (draw 788) follows.
Implemented: depth copies (Z24 -> 24-bit Z bytes, through guest memory: R = bits 23-16, G =
15-8, B = 7-0, A = 255; Z16 / Z16L byte pairs), Z textures for fog (no depth write yet), and
fog in the uber shader. GXSetFog (0x8016EAA8) stores A = a / 2^shift and b = B_MAG *
2^(shift - 24), so the eye depth is A * 2^24 / (B_MAG - (z >> shift)); fog functions linear,
exp, exp2, backward exp, backward exp2. Before: colour read as depth, no fog -> constant mask,
whole picture blurred. After (run scope4): the wall in focus is sharp, the near pipe soft.

## Bump stages and "add previous" (2026-11-14)

Live run in 04_01: "the suits on the suit enemies are grey-white instead of black" (captures
visrefl5 XFB 1597, a cutscene with two agents, and 4104, a dead agent; the same with every
ray-traced effect off). Not the textures: the suit's base texture is dark in 04_01 and 02_01.

The suit draw (956 vertices, 8 TEV stages in 04_01, 9 in 02_01) is the engine's bump material,
which most world and weapon draws use too. Its indirect commands are the SDK's GXSetTevIndBumpST
and GXSetTevIndRepeat patterns:

| stage | order | IND_CMD | what it does |
|---|---|---|---|
| 2 | map 2, coord 2 (tangent texgen), **lookup off** | `06CA30` dynamic S matrix, wraps zero | offset = tangent coordinate x bump S |
| 3 | map 2, coord 3 (binormal texgen), **lookup off** | `16D230` dynamic T, wraps zero, add previous | + binormal coordinate x bump T |
| 4 | map 2 (the lit sphere, 64x64 EFB copy), coord 4 (normal texgen) | `100000` add previous | lit sphere at the bumped normal |
| 5, 6 (, 7) | maps 4, 5 (, 6), coord 4 | `16C000` no matrix, wraps zero, add previous | **the same coordinate again** for the gloss maps |

Colour: `4 x K0 x ((base + map 1) x lit sphere + gloss)`, gloss = map 4 x map 5 (x map 6) x base
alpha. Two things were wrong in gx_uber.frag:

- A stage's coordinate was only computed when its texture lookup was on, so stages 2 and 3 added
  nothing: no bump at all.
- "Add previous" added only the previous stage's offset. It adds the previous stage's whole
  coordinate (wrapped regular coordinate + offset + what that stage added): that is what makes
  GXSetTevIndRepeat's "no matrix, wraps zero, add previous" mean "sample at the same place".
  Behaviour as Dolphin's notes on indirect texturing describe the hardware (facts only). With the
  offset alone stages 5-7 sampled every gloss map at texel (0, 0).

In 04_01 the suit's gloss maps are two disc textures: a vertical gradient (82 at the top) and a
rim map (black centre, 239 at the border and in the corners). Texel (0, 0) of both gave a
constant 82 x 239 / 255 = 77 over the whole suit, x 4 x K0 (33 / 255) = a flat (50, 50, 50) that
hid the dark base. In 02_01 map 4 is the 64x64 environment sphere the frame builds from six cube
faces, whose corner is black: gloss 0, suit dark, but without its rim light. Weapons were flat
black for the same reason.

Now every stage computes its coordinate in 1/128 texel; without a lookup the size comes from
the coordinate's scale registers (BP 0x30 / 0x31 + 2 x coord, SU_SSIZE / SU_TSIZE: 64x64 for
coordinates 2-4 here), and add previous carries the whole coordinate. The tangent / binormal
texgens use the normal texgen's matrix without its 0.5 translation (0.4 x rotation), matrix scale
2^0, so the lookup is at 0.5 + 0.4 R (n + T (S - 128) / 256 + B (T - 128) / 256).

Verified with gxreplay, the same source built with and without the change (the build without
it gives the earlier pictures bit for bit), all `REPLAY MATCHES`:
- 04_01 XFB 1597: suit pixels (50, 50, 50) flat -> dark with folds and a rim light; at
  `WRC_RES_SCALE=4k` the same (EFB-copy textures at the internal resolution keep guest texel
  units). 04_01 XFB 4104: the dead agent dark; the weapon shows the window's warm light instead
  of flat black.
- 02_01 XFB 5885 (agents were dark already): suits stay dark and gain the rim light; 03_01 XFB
  1900, 01_01 / 06_02 / 08_01 XFB 2150: no surface turns white or black; walls, floors and
  weapons gain bump relief and gloss, car paint and windows a reflection (41-57 % of the pixels
  change in 02 / 03 / 04, 18-21 % in the others). The picture as a whole is a little brighter in
  02_01. Not compared against Dolphin or
  the console yet (docs/LIVE_TESTS.md).
- Live: visible run vissuits1 (04_01, 4K / 60 fullscreen, ray-traced effects on, 57-60 fps):
  suits black in the opening cutscene and in combat. Verdict 2026-11-14: "All good, suits look
  right."
- `gxreplay --detail` now prints the coordinate scales (`su size`) and each texgen's matrix.

The survey notes further down ("a lit-sphere lookup ... the second one black", 2026-11-12) were
written with the broken lookup: the second 64x64 copy is an environment sphere built from six
cube faces of a 128x128 disc texture and is sampled at the bumped normal now.

## Internal resolution and presenting (2026-11-11, opt-in)

`WRC_RES_SCALE` (docs/PERFORMANCE.md) makes the EFB images n x the Wii's 640 x 528. The rule:
**everything the CPU can read keeps its native-size result; everything drawn comes from the
scaled images.**

- Draws: the vertex shader still maps EFB pixels to clip space with the native size; the
  viewport is the scaled EFB and scissor / clear rectangles are multiplied by n. No game
  coordinate changes.
- Colour copies: efb_down_lin.comp (linear taps; `WRC_RES_DOWN=exact`: efb_down.comp, one read
  per scaled pixel) first writes the region's native pixels (mean of each n x n block) into a
  native-size image, reused while no draw or clear changed the EFB. The XFB copy (YUYV into guest memory), the guest-memory
  bytes of texture copies (efb_encode / efb_tile) and the CPU fallback path read that image, so
  guest memory holds what a 1x renderer would write up to the averaging.
- Texture copies that draws sample come from the scaled EFB at n x the size. Usual route:
  efb_copy_hi.comp writes the decoded image in one pass (the copy format's bits read back in the
  texture format, as encode + decode would give), when the previous copies to the address were
  sampled in exactly one texture format. Otherwise a scaled encode (enc_hi), decoded when
  sampled (efb_decode.comp unchanged). Copies predicted not to be sampled get neither (most
  copies are only read by the CPU); if one is sampled after all, that generation is decoded from
  the native encode. The descriptor index carries the image's scale in bits 16+, because
  indirect texturing computes texel offsets in guest texels (gx_uber.frag divides `textureSize`
  by it). Copies the GPU path cannot serve (mipmaps, palettes, other layouts) are sampled from
  guest memory at native size, as before. Prediction and numbers: docs/PERFORMANCE.md.
- Depth copies (the scope's autofocus and its depth-of-field mask read them) take the centre
  pixel of each n x n block (no averaging: an edge would give a depth no surface has).
  efb_encode_z.comp encodes them from the depth buffer on the GPU path (guest memory through
  the shared tiling pass, draws through the shared decode, at native size); with
  `WRC_DEPTH_GPU=0` or in check mode efb_down_z.comp fills a native float image that is read
  back and converted on the CPU.
- Not scaled: textures from the disc, line width and point size (1 pixel of the scaled EFB; the
  game's 2D is quads).

Presenting (runtime/gpu/swapchain.cpp, launcher/window.cpp): with `WRC_RES_SCALE` > 1 or
`WRC_PRESENT=vulkan` the window is a Vulkan swapchain instead of GDI (`WRC_PRESENT=gdi` keeps
GDI, which shows the native XFB). At each XFB copy the renderer copies the picture at the
internal resolution into one of three slots; at each VI retrace the present thread shows the
newest slot whose XFB address is the one VI scans out (checked headless: copies go to
0x00F8F5A0 / 0x0101B5C0, the two addresses VI alternates between), scaled into the 16:9
letterbox with a linear blit. So a frame appears when the game flips to it, as on the console.
If VI shows an XFB no copy went to, the guest-memory frame is shown (logged once). Present mode
mailbox, else FIFO; the game's limiter paces. The 5-second `presenter:` line counts frames
from the GPU and from guest memory.

Borderless fullscreen: F11 or Alt+Enter toggles, `WRC_FULLSCREEN=1` starts in it (a popup
window covering the window's monitor; the windowed placement comes back). With the swapchain
the process is per-monitor DPI aware, so the swapchain has the monitor's real pixels.

Status: resolution scaling verified headless (screenshots, validation). The swapchain presenter
and `WRC_FULLSCREEN=1` ran in the visible runs vis4k60 / vis4k60prof (2026-11-11):
3840x2160 swapchain, mailbox, all frames from the GPU, none from guest memory. Not exercised
yet: toggling with F11 / Alt+Enter, resizing, Alt-Tab, another monitor (docs/LIVE_TESTS.md).

## Ray-traced ambient occlusion (2026-11-12, opt-in: `WRC_RT_AO=1`, F6 toggles live)

Code: runtime/gpu/rt.cpp (device, scene, AO), hooks in renderer.cpp (`world_draw`, `world_end`),
shaders rt_ao_trace / rt_ao_blur / rt_ao_apply.comp and gx_uber compiled a second time with
`WRC_GBUF`. Vulkan ray queries from compute shaders (`VK_KHR_ray_query`,
`VK_KHR_acceleration_structure`, `VK_KHR_deferred_host_operations`, buffer device address,
independent blend), enabled on the device only when the switch is set and the GPU has them
(logged; off otherwise). With the switch unset nothing changes: same shader modules, pipelines
and passes (replay of rtao-cap1 XFB 2000 is byte-identical to the build before).

Frame structure the hooks follow (captures scope2 XFB 1830, rtao-cap1 XFB 2000; by state, never
by draw number):
- 6 perspective draws into a 32-pixel viewport (environment cube faces), ~70 orthographic draws
  into 64-pixel viewports, a 256x256 pass: ignored (the world pass needs a perspective projection
  and a viewport of at least half the EFB).
- **World pass** = the frame's first such draw and everything after it with the same XF
  projection and viewport, until an EFB copy or another projection. Its order: one blended sky
  draw without depth write, ~125 opaque draws (57,000 triangles, depth write, no blending, alpha
  test always), then the depth-sorted transparent list: blended decals / glows without depth
  write interleaved with a few alpha-tested cut-outs (alpha test `>= 0x80`), then several
  hundred particle quads (position + colour + texture, no normals).
- **First-person weapon** = its own pass after an EFB copy that clears depth, with another
  projection (1.636 / 2.936 against the world's 1.124 / 2.017), ~11,000 vertices within 0.7
  units of the camera. Since it is not in the world pass it is neither in the scene nor shaded:
  no distance threshold needed. The scope zoom has no weapon pass and a narrow world projection
  (5.43 / 9.74).
- Then orthographic post passes (bloom chain, colour grade, scope depth of field) and the HUD.

What happens with the switch on:
- **Scene**: every opaque world-pass draw whose alpha test cannot fail is transformed to view
  space on the CPU (position matrix per vertex or MATINDEX, as gx_uber.vert) and appended to one
  vertex / index list; at the AO point one bottom-level structure (fast build) + one instance
  are built from it. View space because the game only gives model * view matrices: the structure
  is rebuilt every frame (0.45 ms GPU for 57,000 triangles). Cut-outs are left out as occluders
  (no texture alpha in the scene) but receive AO when drawn before the AO point. Capacity
  524,288 triangles (27 MB), logged once when exceeded.
- **Normals**: a second colour target (A2B10G10R10, view-space normal * 0.5 + 0.5, internal
  resolution) bound from the start of the world pass to the AO point; opaque draws write the
  vertex normal turned to the side the triangle shows, draws without normals the triangle's own
  normal (screen derivatives of the view position). Chosen over reconstruction from depth: the
  smooth vertex normals are what reflections and bounce light need later, the depth buffer is a
  float near 1 (position error ~ z^2 * 6e-6, which shows as faceting when differentiated), and
  the cost is one more attachment only during the opaque part of one pass.
- **AO point**: the first blended draw without depth write after an opaque one, or the end of
  the pass. Sky, decals, glows, particles, weapon, post passes and HUD are drawn after it and
  are not shaded. The cut-outs inside the sorted transparent list also come after it: no AO on
  those few quads.
- **AO**: traced at min(internal scale, 2) x the EFB (`WRC_RT_AO_RES`), 4 cosine-weighted rays
  per pixel (`WRC_RT_AO_RAYS`) of 1.5 units = metres (`WRC_RT_AO_RADIUS`), occlusion weighted
  (1 - t / radius)^2, origin offset along the normal by the depth uncertainty. The ray pattern
  is a fixed 4x4 screen tile (no change from frame to frame, so nothing flickers; no temporal
  accumulation); two depth-aware 7-tap passes remove it; rt_ao_apply.comp upsamples depth-aware
  to the internal resolution and multiplies the colour in place (alpha untouched), fading the
  effect between 60 and 120 units and on pixels brighter than 0.7 (lamps).
  `WRC_RT_AO_STRENGTH` (0-1), `WRC_RT_AO_DEBUG=1` shows the AO alone (half grey).
- CPU-visible copies are made from the shaded EFB like any other pixel: no path of their own.
- One pass per world pass (two sets of scene buffers, see the shadows section); they are free
  again after the frame's XFB wait (`rt::collect`).
  The 5-second line reports `RT AO x ms GPU per frame (scene build, trace + filter + apply)`.

Verified headless (level 03_01): validation layer 0 messages (rtao-val1, replays of both
captures); weapon and HUD unchanged, contact shading under pipes, behind barrels, in corners
(rtao-val1 against rtao-cap1; 4K crops rtao-4k60-ao0 / ao1); consecutive frames while walking and
turning are stable (rtao-turn-dbg); scope zoom frame renders with its depth of field intact.
Cost on the RTX 5080 with another program using the GPU: 0.5 ms at 1x, 0.9 ms at 4K / 60
(57-60 fps with and without). Not checked: fights with many particles, other levels, F6 and the
two present paths live. To be judged live (docs/LIVE_TESTS.md).

Visible run visrtao1 (2026-11-12, fullscreen 4K / 60, swapchain presenter, 5 minutes of
play in 03_01): look judged good, F6 toggled 14 times. AO 0.7-1.2 ms GPU per frame, growing with
the scene (16,000 -> 140,000 triangles; scene build 0.35 -> 0.76 ms). 59-60 fps in most 5-second
intervals, dips to 52-57 in some; not attributed (they do not follow the AO cost, and no run of
the same route without AO was made). Still opt-in: the default is decided after more live runs.
Comparison run visrtao1-off (same settings, AO not enabled, the same route played again;
another program on the GPU in both): 5-second intervals after 25 s, AO on / off: mean
58.5 / 58.6 fps, below 58 fps 16 / 10 of 55, below 56 fps 8 / 5, lowest 51.6 / 40.9. Both runs
dip, at different moments, and the routes differ (draws per copy do not line up): no frame-rate
cost of the AO shows in the mean; a small one in the dips is neither shown nor excluded. The
dips themselves are not an AO matter (docs/PERFORMANCE.md).

### Bounce light (2026-11-12, opt-in: `WRC_RT_GI=1` together with `WRC_RT_AO=1`, F7 toggles live)

- The scene carries **materials**: per vertex the base texture's coordinate, the channel colour
  and the texture's descriptor index (`rt::Material`, `State::Attr`, 16 bytes per vertex). Base
  texture = TEV stage 0's map when it is a texture from memory (not an EFB copy); in every opaque
  world draw of the captures stage 0 is map 0 with texgen 0 from texture coordinate 0. The
  coordinate goes through the texgen matrix and post-transform on the CPU as gx_uber.vert does;
  the colour is channel 0 without the lights (see the survey below). The trace shader reads them
  at a hit (primitive index + barycentrics) and samples the renderer's texture table (set 1,
  binding 2, now also visible to the compute stage).
- With the switch, an AO ray that hits adds the occluder's albedo (base texture, mip 3; grey
  without one) to the multiplier, with the weight of the occlusion it replaces. Reasoning: the
  pixel is albedo x baked light E; an occluder under light E' sends back albedo' x E'; baked
  light is smooth over the 1.5 m ray, so E' / E = 1. Never brighter than unoccluded. The AO images
  are RGBA16F now (RGB multiplier, A distance).
- Verified: replay of rtao-cap1 XFB 2000 and headless runs rtgi-val1 (validation, 0 messages),
  rtgi-4k60 (60 fps, 0.85-0.9 ms GPU for AO + bounce: no measurable cost on top of the AO).
  The effect is small: contact shading a little lighter and tinted (yellow by the floor stripe).
- Visible run visrtgi2 (4K / 60 fullscreen, F7 toggled 67 times): "subtle, but visible".
  0.83 ms GPU for AO + bounce, mean 59.1 fps. Stays opt-in.

### Survey for shadows and reflections (level 03_01, 2026-11-12; `gxreplay --detail` light lines)

Captures rtao-cap1 XFB 2000 / 2200, scope2 XFB 1830 and four frames while firing (rtfire-cap):
- **No light to shadow.** Channel control of the world's draws: `0x74D` (unlit, vertex colour:
  particles), `0x742` (ambient from the vertex colour, no light), `0x74E` (the same plus lights
  0 and 1). Those two lights are the same in every draw and frame: colour 0x181818 (9 %), no
  attenuation, positions thousands of units away on opposite sides: fill lights. The lamps, their
  pools of light and the dark corners are baked into vertex colours. Firing adds no light. The
  only real lights (four, warm / cool, directional) are on a few weapon-pass draws.
- **No reflective material.** 79 of ~125 opaque world draws sample two 64x64 EFB copies through
  a normal-source texgen with indirect (bump) offsets. These are built by the first passes of the
  frame (6 cube faces of 32 pixels, then 66 lit draws into 64x64) and are a lit-sphere lookup:
  a soft grey blob at most ~10 % bright here, the second one black. It is per-pixel bump
  lighting, not a mirror image of the surroundings; replacing it with traced reflections would
  turn lighting into mirrors on concrete.
- So in this level the game's data gives ray-traced shadows and reflections nothing to attach
  to. What could still be done: look at other levels (outdoor ones may have a sun, some may have
  water or glass with their own programs), or reflections on surfaces chosen by us (an invented
  look: a design decision).

### Survey of eight more levels (2026-11-12, runs rtsurvey-NN_NN, XFB 2150 of each)

Start-level overlays `userdata/overlay/levelNN_NN` (01_01, 02_01, 04_01, 05_01, 06_02, 07_01,
08_01, 09_01), 80 s headless each; all load and render gameplay (contact sheet in
`logs/runs/rtsurvey-sheet/`). Lights on world draws, by position and attenuation:

| level | scene | fill lights (far, no attenuation) | local lights (near, distance attenuation) |
|---|---|---|---|
| 01_01 | tunnel / bunker | 0x181818 | **two spot lights** red 0xFF0000 / blue 0x0000FF at one point 25 units ahead, opposite directions (a rotating beacon), on 264 draws; a white one on 4 draws |
| 02_01 | airport hall | none on the world (all `0x742`) | none |
| 04_01 | Library of Congress | 0x181818 | **one point light** cyan 0x99E5FF, 9 units away, on 49 draws (in one of the two frames) |
| 05_01 | offices | 0x181818 | none |
| 06_02 | street, night | 0x181818, 0x5B5B5D, 0x444444 | none |
| 07_01 | street, burning sky | 0x282828 | none |
| 08_01, 09_01 | alien base | 0x181818, 0x5B5B5D, 0x444444 | none |

- No level has a sun or any light that carries the scene: outdoor levels are baked too.
- **Local lights exist** in 2 of 9 levels looked at: lights whose distance attenuation is not
  constant (K1 or K2 non-zero) at a finite view-space position. That is a structural signal, and
  those are what ray-traced shadows could shadow. It needs: a per-frame list of such lights from
  the draws' XF registers; the part of each pixel's colour that comes from them (a third target
  written by the WRC_GBUF shader variant: local-light share of the channel colour); a shadow ray
  per light per pixel against the scene; and the colour scaled by 1 - share x (1 - visibility),
  which is exact where the TEV modulates by the channel colour.
- Reflections: still no signal. Every level uses the same lit-sphere lookup; large blended draws
  that might be glass (05_01, 06_02, 08_01) carry nothing in their state that says so.

### Shadows of the game's local lights (2026-11-12, opt-in: `WRC_RT_SHADOWS=1`, F8 toggles live)

Works alone or with `WRC_RT_AO=1` (either switch brings up the device features, the scene and the
world pass's extra targets; F6 / F8 switch the two effects separately).

- **Which lights**: a light of colour channel 0 with spot / distance attenuation (channel control
  bits 9-10 = 3) whose distance terms K1 or K2 are not zero, at a finite view-space position
  (`rt::light_slot`, `gx_uber.vert light_term`: the same test). The far fill lights (K = 1 0 0)
  and the lit-sphere pass's lights do not match. Per world pass a list of up to 8 light positions;
  lights at the same place (01_01's red and blue beacon cones) share an entry and a ray. A draw
  takes its first local light's entry (push constant `rt_light`).
- **What a blocked light takes away**: the third colour target (RGBA8, written by opaque world
  draws) holds, per pixel, colour without the local lights / colour with them (RGB) and the light
  entry (A). gx_uber.vert passes channel 0's colour without the local lights (`lit_rest`);
  gx_uber.frag (WRC_GBUF variant, lit draws only) runs the TEV stages twice, first with that
  colour, then as set up, and writes the ratio after fog. A first version took the ratio of the
  channel colours alone: wrong here, the stages scale (x2, x4) and clamp, so a wall whose blue was
  saturated by the beacon turned yellow in the shadow. With the stages run twice the shadowed
  pixel is what the game would have drawn without that light.
- **Rays**: in rt_ao_trace.comp, one per pixel with a local light whose share is below 0.98, from
  the surface to a point on a sphere of 0.15 units around the light (`WRC_RT_SHADOW_SOFT`; the
  AO's fixed 4x4 pattern), ending 0.5 units before the light (`WRC_RT_SHADOW_LAMP`: the lamp's own
  housing). Visibility goes through the AO's two filter passes (pixels without a local light are
  left out of the filter) and the depth-aware upsample; rt_ao_apply.comp multiplies the colour by
  mix(ratio, 1, visibility). No distance or brightness fade (`WRC_RT_SHADOW_STRENGTH` 0-1).
- **Two world passes in a frame** (found with this work): level 01_01 draws 46 distant opaque
  draws with the world's camera first, copies them to a half-size texture, clears the EFB and
  then draws the scene. The world pass was taken to be that first part (3,000 triangles), so AO
  and bounce light did nothing visible there. Now a copy that clears the EFB allows another world
  pass with the same projection and viewport (the weapon pass has its own projection); each gets
  its scene and trace. There are two sets of scene buffers and structures (a mid-frame wait for the
  first pass cost 10 fps at 4K / 60); a third pass in a frame (01_01's opening seconds) still
  submits and waits (`rt::pass_pending`). The 5-second line gives passes per frame.
- Verified: replays of 03_01 (rtao-cap1 XFB 2000) off / AO / AO + bounce byte-identical to before
  the change; `WRC_RT_SHADOW_STRENGTH=0` byte-identical to off (01_01 XFB 2000); 01_01 XFB 2000 /
  2150: the beacon's blue / red is gone from the right tunnel wall behind the wreck and the ribs,
  the wall keeps its unlit colour; 04_01 XFB 2150: the light is behind and below the camera, the
  picture barely changes. Headless with validation: rtsh2-val-01_01 (shadows + AO + bounce,
  0 messages), rtsh2-val-04_01 (shadows alone, 0 messages). 4K / 60 headless in 01_01 (runs rtsh2-4k60-*, a
  shared GPU, 5-second lines in gameplay): off 59 fps; shadows alone 53-60 fps,
  0.9-1.6 ms GPU; AO + bounce + shadows 51 fps, 1.5-1.8 ms GPU. So with everything on
  this level does not hold 60 at 4K: two passes mean two scene builds and two traces per frame
  (03_01 has one). Visible run visrtsh1 (2026-11-12, 4K / 60 fullscreen, all three on,
  5 minutes in 01_01): looked good; median 59.6 fps over the 5-second lines, lowest 54.8, 7 of 55
  below 57; 0.63-1.54 ms GPU per frame (about 1.4 with two passes, 0.8 with one); F8 14 times,
  F7 14, F6 twice.
- Limits: the game culls to the view, so occluders outside the frustum cast nothing (04_01's
  light behind the camera: only what is on screen can shadow); one light entry per draw (a draw
  lit from two places is shadowed by the first light's ray for both); colour channel 1 and the
  alpha channels are left alone; blended draws and cut-outs after the AO point are not shadowed
  and cut-outs do not cast; characters cast and receive like the world. Seen in 2 of 9 levels'
  opening areas; other places were not surveyed.

### Ray-traced reflections (2026-11-14, opt-in: `WRC_RT_REFL=1`, F9 toggles live, F5 debug views)

On main since 2026-11-14 (developed on branch `rt-reflections`). Stage 1 of the plan: reflections of what the game draws this frame.
Works alone or with the AO / bounce light / shadows. Not part of the PC defaults.

**Materials** (`runtime/gpu/materials.cpp`). The game's data does not say what a surface is made
of, so it is inferred per draw and kept overridable:
- Survey (`WRC_MAT_SURVEY=1` with any RT switch: `<run>/materials/survey.csv` + `tex_<hash>.png`;
  runs matsurvey-NN_NN, 12 levels' opening areas, walking a little): 172 different base textures
  on opaque world draws. Per texture: content hash, colour statistics of level 0 (mean, saturation,
  fine contrast, bright share), and how the game draws with it. Asset names were not used: they
  are inside the engine's compressed containers, which the project does not parse.
- **The game's own hint**: about half of the opaque world draws carry its bump + specular stages
  (indirect stages / a stage sampling the lit-sphere EFB copies, 7-9 TEV stages); the rest are
  plain (1-4 stages). Painted block walls, metal, pipes, panels, props are "shaded"; concrete,
  plaster, dirt, decals, signs are plain.
- **Nothing reflects without a table entry** (since live run visrefl6, see below). The rules
  that follow are kept as a hint for filling the table and apply only with `WRC_MAT_INFER=1`.
- **Inferred classes** (`mat::classify`, `WRC_MAT_INFER=1` only), strict since the second live run: a draw reflects without
  a table entry only when all of this holds: it has the game's bump + specular stages; its base
  texture is smooth (fine contrast below 0.03) and so is its bump texture (below 0.04); it is not
  rust / wood / earth coloured; and it is part of the level's static geometry (see the matrix
  slot below). It then gets a coat of paint's reflectance (**painted**, 0.05) and a low roughness
  (0.03 + fine contrast x 3): a sharp reflection, visible at flat angles. Mostly bright texels ->
  **emissive**; everything else **matte**. **Metal, floors and glass are never inferred.**
- Why so strict (live run visrefl2, 02_01): the first rules were "shaded + grey + dark = metal",
  "other shaded = painted" and "plain grey facing up = glossy floor". The airport floor is carpet
  (speckled base textures, one weave bump texture shared with the fabric wall panels), bags and
  seat cushions are dark woven fabric, the NPCs wear dark smooth suits: all of them came out
  shiny, and every grey thing with a top (bags, boxes, tables) got a glossy top from the floor
  rule. Texture statistics cannot tell a steel door from a suit. What they can tell is grain
  (carpet, fabric, gravel, rough concrete: fine contrast in the base or the bump texture), and the
  draw's matrix tells level geometry from characters and props.
- **Matrix slot**: draws that share a position matrix share a slot (`rt::scene_add`); the slot
  most vertices use is the level's static geometry (its matrix is the view matrix). Only that slot
  reflects, unless the table names the texture: characters and props (their own model matrix, or
  per-vertex matrices) stay matte.
- **Table** `tools/recomp/config/RCJP8P/materials.txt` (compiled in; a file named by
  `WRC_MATERIALS` is read after it and wins): `<content hash> <class> [reflectance] [roughness]`,
  hashes and numbers only. A table entry applies whatever the rules or the matrix say. So far:
  matte corrections (rubble, grass, planks, clouds, rock, skin, 02_01's five carpets, the woven
  bag fabric) and six textures that are plainly metal or car paint in the survey sheets (shutter,
  cabinets, galvanised panel, 02_01's chrome trim at 0.45, a car body). Checked: a test file that
  makes 03_01's floor texture glossy changes exactly that floor. **This table is where real
  reflective surfaces have to come from**, texture by texture, as in the Quake / Doom RT mods.
- **The table filled, first round** (2026-11-14, 93 entries): start-level overlays for 34 more
  sub-levels (47 in `userdata/overlay`), a survey run standing still at 43 start points of all
  nine levels (runs matsurvey3-NN_NN, each with a captured frame): 799 different base textures.
  Candidates (everything shaded, plain floors, and plain textures above a small area: 623) were
  looked at on contact sheets, 40 at 168 pixels each, with what the rules infer beside them; 80
  got an entry: 34 metal (steel doors, ducts, shutters, cabinets, chrome, brass, aluminium
  panels, riveted and diamond plate), 10 floor (polished marble, granite, tiles and wood: up-facing
  only, so table tops too), 28 painted (marble and granite on walls, varnished wood, car bodies,
  an aircraft hull, glazed panels) and 8 matte (plaster, cinder blocks, rusty metal the rules let
  through). Floors and marble are sharp (roughness 0.05, under the filter's threshold): at 0.06-0.10
  the dark checker floor of 06_05 showed blocky edges. Checked on 4K replays of the survey's
  frames with the class view: 04_01's marble floor mirrors the plinths and walls, 06_05's checker
  floor the furniture, 05_03's wooden floor the lit doorway; 03_04, 07_01, 06_11 nothing odd.
  What this round does not cover: only what is in view standing at each start point; 98 of 141
  campaign sub-levels have no start point surveyed; characters, weapons and props were left out
  on purpose except cars.
- Per pixel: a fourth colour target (RGBA8: reflectance, roughness, class + table flag, matrix
  slot) written by opaque world draws from a push constant. It exists only in runs with
  `WRC_RT_REFL=1` (its own fragment shader variant `gx_uber_m_frag`): bound but unused it cost
  level 01_01 its 60 fps with the other effects.

**What a ray sees** (rt_refl_trace.comp), one ray per pixel of a reflective surface, along the
mirrored view direction, spread over a disc by the roughness (16 directions on a fixed 4 x 4
screen pattern), up to 400 units:
- a hit that is on screen and visible (depth matches): the frame's own colour there, exact;
- a hit elsewhere: **base texture x light texture x gain**. Found here: the walls and floors are
  not lit by vertex colours (the earlier note above said so; that holds for pipes, props and
  characters) but by a **lightmap**: a second texture multiplied in through coordinates inside
  0-1, with black vertex colours. The renderer picks that texture per draw (a later stage's
  memory texture whose coordinates stay inside 0-1 on every vertex) and measures the gain by
  running the draw's TEV stages on the CPU (`tev_eval`, floats) with base = light = 0.5, the
  other textures at their mean colour, and the channel colour at 0 and at 1; per vertex the
  channel colour picks between the two results. Debug view 2 draws the whole picture this way
  with primary rays: close to the game's own picture in 03_01, 01_01 and 05_01 (lamps and other
  blended draws missing);
- no hit, the ray leaves through a pixel with nothing in the depth buffer: the sky's colour there;
- else nothing (black; `WRC_RT_REFL_AMBIENT` > 0 gives that part of the previous frame's average
  picture instead).
Traced at up to 3x the EFB (1920 x 1584; `WRC_RT_REFL_RES=n` sets n x the EFB, up to the internal
resolution): at 2x like the AO, with the filter, a reflection on a 4K picture is a blur; at the
full 5x a mirror filling the screen cost 3.6-3.9 ms of GPU and 35-38 fps (run visrefl3). Filter: depth-aware passes only when a
surface of the pass is rough enough to need them (roughness 0.06: two passes; 0.2: four); the
inferred materials are below that, so by default nothing is filtered.
Composite in the AO's apply pass, before the AO multiply: colour + max(reflection - colour, 0) x w,
w = Schlick Fresnel on the vertex normal (rising to 1 - roughness at flat angles) x
(1 - roughness)^2 x `WRC_RT_REFL_STRENGTH`; metal tints the reflection with its own colour.
**Only what is brighter than the surface is added.** The first version laid the reflection over
the surface (colour x (1 - w) + reflection x w, and a grey ambient for rays that saw nothing). In
the first live run (visrefl1, 4K / 60, 02_01) that read as "many textures are smudged": the
reflection is blurred by the roughness and traced at 1280 x 1056, and most surfaces mirror
surfaces like themselves, so the blend replaced texture detail with a soft copy. Shown on the two
frames captured in that run (F12), replayed at 4K with the commit of the run and with the fix
(`WRC_RES_SCALE=4k WRC_SHOT_HIRES=1` on gxreplay writes the full-resolution picture): the fabric
wall and the block next to the box lose their pattern with the old blend and keep it with the new
one. The game's picture already holds each surface's look under its surroundings; what
reflections add is the light of lamps, screens and lit walls on surfaces darker than them.

**The view matrix** is recovered per pass: the position matrix most scene vertices are drawn with
(57,209 of 57,889 in 03_01: the level's static geometry is in world space) and is a rotation. Its
second column is the world's up direction (Y is up), used for the floor class. This is also what
stage 2 (keeping geometry across frames in world space) and a temporal filter need.

**World pass found late in level 02_01** (also affected the AO): the pass was ended at the first
blended draw after an opaque one, and 02_01 draws a blended sky layer after its first four draws:
342 triangles in the scene. Now a blended draw ends the opaque part only when 90 % of the opaque
draws the pass had in the previous frame have been drawn: 102,713 triangles. Single-frame replays
have no previous frame and behave as before.

Switches: `WRC_RT_REFL_STRENGTH` (1), `WRC_RT_REFL_DIST` (400), `WRC_RT_REFL_AMBIENT` (0),
`WRC_RT_REFL_CAL` (1: brightness of texture x light x gain against the frame),
`WRC_RT_REFL_DEBUG` 1-4 / F5: material classes (grey matte, green painted, blue floor, yellow
metal, red emissive), the scene's materials by primary rays, reflections alone, where the rays
end (stage 2). Development only, by the variable: 5 = no reuse of the frame's colour (every hit
shaded by the scene's materials), 6 = the normals the rays start from. To find what a ray hits:
`WRC_RT_SCENE_LOG=1` lists the scene's draws in order (stderr: triangles, texture, view-space
box, gain), `WRC_RT_SCENE_SKIP=a-b` leaves draws a..b out (bisect on a 4K replay by the
brightness of the spot), `WRC_RT_SCENE_DUMP=n` prints draw n's vertices and normals.

Verified (headless; one live run, see below):
- Replays byte-identical to the main build: off and AO + bounce + shadows, 03_01 XFB 2000 and
  01_01 XFB 2150.
- Validation layer, 0 messages (in `stdout.txt`: the layer prints there, the log has none):
  reflections in 01_01, 02_01, 03_01, 04_01, 05_01, 06_02, 08_01 (rtrefl-cap-*, rtrefl-w2-02_01),
  all four effects in 01_01 (rtrefl-val-01_01, two passes per frame).
- Pictures: 02_01's polished floor reflects the lit billboard, the ceiling lights and the counters
  (run rtrefl-w2-02_01 against rtrefl-w2off-02_01); 05_01's desk front reflects the carpet; in
  03_01 and 01_01 the change is small (painted walls and floors at flat angles, the metal barrel).
- 4K / 60 headless (runs rtrefl-p2-*, rtrefl-4k60-02_01-*; last 30 s):

  | level | off | reflections alone | AO + bounce + shadows | all four |
  |---|---|---|---|---|
  | 01_01 | 59 fps | 60 fps, 1.04 ms GPU | 60 fps, 1.42 ms | 57-60 fps, 1.6 ms |
  | 02_01 | 53-60 fps | 59-60 fps, 0.92 ms | | 52-60 fps, 1.2 ms |
  | 03_01 | | | | 60 fps, 1.05 ms |

Live run visrefl1 (2026-11-14, 02_01, 4K / 60 fullscreen, all four effects, the first blend):
"many textures are smudged" (fixed as described above; the fix is checked on that run's two
captures and in headless 4K pictures of 02_01, runs rtrefl-b3-02_01-*: floor tiles stay sharp,
validation clean; not seen live yet). Frame rate in gameplay 46-60 fps, median about 56, RT
1.1-1.5 ms GPU; the first ten seconds of the level ran at 16-24 fps with two passes per frame and
1.4-1.9 ms GPU per copy. Headless the same seconds hold 58-60 fps with all four effects (runs
rtrefl-4k60-02_01-*), so the cause of that drop is open. F9 / F5 were not pressed.

Live run visrefl2 (2026-11-14, 02_01, 4K / 60, all four effects, the second blend): "the
airport floor is a carpet, should have no reflections"; "bags and suitcases are smudgy without
details"; "NPCs' clothes are smudged and reflective" (three screenshots). Cause and fix: the
strict rules, the matrix slot and the table entries above, plus sharp full-resolution
reflections. Checked on the first run's two captures replayed at 4K with the class view: carpet,
suits, bags, cushions and fabric walls matte, the chrome trim reflects; 03_01, 01_01 and 05_01
frames: next to nothing reflects there now. 47-60 fps in that run, 21-22 fps for 20 s near its
end (RT 2.9-3.4 ms GPU then, one pass; not looked into).
After the change, headless 4K / 60 (runs rtrefl-p3-*, a GPU busy with other work: the three older
effects alone ranged 53-60 fps in 01_01): 02_01 reflections alone 57-60 fps, 0.92 ms GPU;
01_01 all four 51-58 fps, 1.8-2.6 ms. Validation clean, replays off / AO + bounce + shadows still
byte-identical to main.

Live run visrefl3 (2026-11-14, 02_01, the strict rules, reflections at 5x): "reflections on the
metal detector show the skybox under certain angles" (screen recording). The gate's panels use
the trim texture listed as metal, so they mirror the hall; the game draws only the part of the
level that is in view but always the whole sky dome (a shell of about 115 units around the
camera), so a ray towards a wall that was not drawn ends on the sky. Now the sky gives nothing to
a ray unless the hit is on screen (`hit_material`: a draw whose matrix puts it at the camera, the
translation small against the distance of its vertices, gets gain 0; an on-screen hit still
shows the frame's own colour). Checked on the frame with the gate from run visrefl1 at 4K: the
tan band on the frame next to the gate (the sky, which I had first read as a lit wall) is gone,
the red-lit wall inside the gate still reflects. The trim texture's reflectance is 0.30 now. No
complaint about the carpet, bags or suits in this run. Frame rate 46-60 fps, 35-38 fps for 30 s
at the gate (see the resolution above). Not seen live with these changes.

**Stage 2: level geometry kept across frames** (2026-11-14; `WRC_RT_REFL_CACHE=0` turns it off).
The game draws only what is in view, so a mirror facing the camera had nothing behind the viewer
to reflect, and reflections ended where the drawn geometry ended.
- What is kept: the draws of the world's matrix slot (the level's static geometry: model matrix =
  identity, so view position x inverse view matrix = world position). Each is added once, keyed
  by a hash of its vertex positions, with its attributes (texture coordinates, texture indices,
  gain) as they were. Characters, props, doors (their own matrices) and the sky are not kept.
  A draw is kept only when the same geometry comes again in a later frame: level 05_03 has
  geometry animated in world space, which has a new key every frame and filled the million
  triangles within seconds (1,037,817 kept in run rtrefl-tab-05_03; 97,479 in 227 draws with the
  rule, run rtrefl-tab2-05_03; 03_01 unchanged at 61,896).
- Where it lives: a second bottom-level structure in world space (up to 1,048,576 triangles,
  54 MB), rebuilt only when it has grown and at most every 30 frames; every pass's top-level
  structure instances it with the pass's view matrix beside the pass's own geometry. Geometry in
  view is in both; the ray takes either.
- Instance masks: the kept geometry is seen by reflection rays only. AO and shadow rays use mask 1
  (the pass's own geometry), so their pictures are unchanged (checked byte for byte against main).
- Forgetting: a draw not drawn for 3,600 frames is dropped (checked every 1,800 frames, or when
  the capacity is reached); everything is dropped when no world pass was recorded for 30 frames
  (a loading screen or menu: another place may follow, and the texture table the kept attributes
  point into may change). Destructive changes happen only before the frame's first pass, when the
  GPU has finished the previous frame; additions only append.
- Debug view 4 (F5 / `WRC_RT_REFL_DEBUG=4`): where each reflection ray ended: green the pass's own
  geometry, blue kept geometry, red nothing.
- Verified headless (runs rtrefl-s2*, 4K): 03_01 with a test file that makes the floor a mirror
  and a scripted look-up and turn: 61,896 triangles kept from 127 draws; in view 4 the floor's
  rays end on kept geometry where the level is no longer drawn, none on nothing (the run without
  the cache ended in another pose: the script's turn is not repeatable, so there is no same-pose
  pair). Validation clean in 03_01, 02_01 (161,890 kept triangles) and 01_01 with all four
  effects and two passes per frame (108,985-129,142). Replays off / AO + bounce + shadows
  byte-identical to main.
- Cost: none measurable. 02_01 at 4K / 60 with all four effects: 58-59 fps and 1.02-1.06 ms GPU
  with the kept geometry, 56-59 fps and 1.02-1.14 ms without. The 01_01 numbers of this afternoon
  are not usable: another program held 45 % of the GPU, and the three older effects alone
  ran at 37-44 fps there (60 in the morning); with and without the kept geometry it was 38-41 and
  31-45 fps.
- Live run visrefl4 (2026-11-14, 02_01, 4K / 60 fullscreen, all four effects): the security
  gate's reflections "looked good". 117,000 kept triangles at the level's start, up to 338,000
  later, falling back as places left behind aged out. 40-60 fps with another program on the
  GPU for all but the first minute (lowest stretch 40-42 fps for 45 s with the RT cost flat at
  1.7 ms); 60 fps in the level's first seconds. F9 / F5 / F12 not pressed. Stays opt-in.
- Live run visrefl5 (2026-11-14, 04_01, 4K / 60 fullscreen, all four effects, the table's first
  round; 95 s, two frames captured with F12): "the suits on the suit enemies are grey-white
  instead of black; the reflections on the floor are also distorted; the direct mouse aiming is
  off". The suits and the aim were not this branch (both reproduce without it; fixed on main:
  bump stages without a lookup, gameplay mode in 04_01) and came in with a merge of main.
- **Floors are flat, whatever their vertex normals say** (the distorted floor). On the frame
  captured in the corridor a pale, leaf-shaped patch lay across the floor's reflection, through
  the dead agent. What it was not: the body (leaving its 17 draws out changed nothing), a
  polygon the game culls (one-sided rays changed its shape, not its presence), triangles at the
  eye, an over-bright hit. Bisecting the scene's 326 draws by the patch's brightness gave the
  floor itself: the rays of the patch hit the floor they started from. That stretch of marble
  floor (128 vertices in the plane y = 18.58) has vertex normals that point down and lean with
  z: (0, -1, 0) at one edge, (0, -0.84, -0.52) in the middle, (0, -0.44, -0.89) at the other, up
  to 64 degrees off the surface. They are made for the game's own gloss (the lit-sphere lookup),
  not for a mirror; turned to the viewer's side they sent the mirror direction into the floor,
  and the "within 14 degrees of up" snap did not reach them. Now (`shaders/rt_surface.glsl`,
  used by the trace and by the composite's Fresnel and floor weight) the surface's own
  orientation is taken from the depth picture around the pixel (the two one-sided differences
  must agree, so edges say nothing), and where it faces up the reflection is about the world's
  up; elsewhere the vertex normal as before. Using the surface's orientation wherever the
  vertex normal is far off it was tried and dropped: the rounded corners of the train in 01_04
  are few flat faces with smooth normals and mirrored the lit advertisement in speckles.
  Shaded hits also clamp at white now (the gain measured at mid-grey was 4.0 on a character's
  head). Checked on 4K replays: the patch is gone and the floor mirrors the doors, the columns,
  the painted vault and the body; the cutscene frame of the same run is unchanged; ten survey
  frames of other levels unchanged where the table had not changed since their earlier pictures.
  After the merge of main: effects off and AO + bounce + shadows byte-identical to main's build
  on four captures (03_01, 01_01, the two frames of this run), validation clean with all four.
  Headless in 04_01 with the merged build (runs rtrefl-m-*): validation clean with all four
  effects, the input layer enters gameplay mode; 4K / 60 with all four 45-59 fps at 1.8-1.9 ms
  GPU for the ray tracing, against 48-60 fps with every effect off in the next run (other
  sessions were using the machine: no clean number for the cost of the frame rate).
  Seen on the way, not changed: the metal trim of the train's cab in 01_04 mirrors the lit
  advertisement beside it in a broken, scratch-like pattern (a rough metal entry of the table,
  16 directions per pattern); to judge live.
- Live run visrefl6 (2026-11-14, 04_01, 4K / 60 fullscreen, all four effects, the merged build,
  300 s, one frame captured in the lobby): "looks better, but performance is really down. The
  house walls should not be reflective: they are stone walls."
- **Stone reflects as a floor only, and the rules no longer make anything reflect.** Two ways a
  stone wall could mirror: the table's first round had ten polished-stone textures (marble,
  granite, terrazzo) as "painted", which reflects at any angle, and the same textures cover
  walls, plinths and stairs; and the rules took plain shaded stone for paint (the survey of
  04_01's start alone has three such textures facing sideways; the route of the run goes far
  beyond what was surveyed). The three frames captured in the two runs show reflections on
  floors and a picture frame only, so which wall was meant is not pinned down; both ways
  are closed. The ten entries are "floor" now (facing up within 37 degrees, sharp); the rules
  are off unless `WRC_MAT_INFER=1` (the fourth kind of wrong guess after carpet, bags and
  suits). The class view (F5, first view) shows what really reflects: the floor class only
  where it faces up, and no red for bright textures that are not in the table (the Library's
  pale walls were all "emissive" there, which read as if they reflected). Still reflecting in
  the Library by the table: varnished wood (bookcases, galleries, wainscot: 0.04 at roughness
  0.10, large areas in 04_03 / 04_09), picture frames and other metal. Checked on replays:
  class views of eight 04 start points (walls matte, floors blue), validation clean, off and
  AO + bounce + shadows byte-identical to main on four captures.
- The frame rate of run visrefl6: 39-60 fps, median 56. Not attributable to this branch from
  that run: for 35 s the player stood on one view (the same 26,676 triangles every interval)
  and the rate went 49, 39, 46, 59, 48, 46, 58, 48 fps while the ray tracing's GPU time stayed
  at 1.1-1.3 ms; another game had started on the same GPU one minute before the run
  and a second copy of this game ran in another session afterwards (GPU at 99 % when checked).
  The ray tracing's own time in the run: 0.9-1.3 ms per frame where the level draws one world
  pass, 1.6-2.8 ms where it draws two.
- Measured afterwards with no other game on the GPU (headless, 04_01 at 4K / 60 = 5x internal
  resolution, 80 s each, runs rtrefl-p-* and rtrefl-q-*; single runs, a few fps of noise between
  runs). Everything sits at 58-60 fps except the 20 s in the lobby with the two agents, where
  the mirror floor fills much of the picture; fps per 5 s there:

  | effects | fps in the lobby stretch | ray tracing, GPU ms |
  |---|---|---|
  | off (two runs) | 55-60, 53-59 | - |
  | AO + bounce + shadows (two runs) | 55-56, 51-57 | 1.1-1.3 |
  | all four (two runs) | 46-52, 45-56 | 1.75 (trace + filter + apply 1.2) |
  | reflections alone | 45-55 | - |
  | all four, reflections traced at 1x the EFB instead of 3x | 51-54 | 1.4 (0.9) |

  So that spot is at the GPU's limit at 5x even with every effect off; the three older effects
  take 2-4 fps there, the reflections another 2-5, and a lower trace resolution gives about 2
  back. No single large cost was found; not changed. Candidates if it matters: the material
  target is a fourth colour attachment written by every opaque world draw at the internal
  resolution (its data would fit an index in the normals target's unused alpha), and the trace
  resolution (`WRC_RT_REFL_RES`). A run with the reflections at 2x did not follow the same
  course (no return to 60 at the end) and a last run with effects off overlapped a visible run
  of another session: both left out.
- **Where the lobby's time goes** (same runs, the renderer's own breakdown per frame; the
  figures step by about 0.4 ms). The limit there is the command processor's thread, not the
  GPU (12-13 ms of GPU work per frame): the thread decodes vertices (5.0 ms), records the draws,
  and at the frame's XFB copy waits for the GPU to finish, and the sum is the frame.

  | effects | record | wait for the GPU | thread, total | fps |
  |---|---|---|---|---|
  | off | 2.9-3.0 | 1.7-2.6 | 11.3-12.4 | 58-60 |
  | AO + bounce + shadows | 4.6 | 2.9 | 14.3 | 55 |
  | all four | 5.0-5.5 | 4.2-4.6 | 16.0-16.9 | 51-52 |

  A profile of that thread (`WRC_PROFILE=50:10 WRC_PROFILE_THREAD=cp`, new) puts the ray
  tracing's CPU share in `rt::scene_add` (about 1.5 ms per frame with three effects, 2.1 with
  reflections: positions, indices, and per vertex the texture coordinates and gain a hit is
  shaded with) and 0.3 ms in the per-draw material work (the TEV evaluated twice per draw).
- **Cuts** (picture byte-identical on the four reference captures with all four effects): the
  per-draw constants of `scene_add` are worked out once per draw (the matrix slot of the
  previous draw first, the gain unless the draw's colour comes from the vertices, the texgen's
  default matrix); a pass without a reflecting draw gets no reflection trace, filter or
  composite (the lobby frame has a small pass of distant scenery before the scene). Measured
  afterwards with the GPU free (runs rtrefl-s-*): all four 48-53 fps in the lobby stretch with
  record 5.0-5.2 and wait 4.2 ms, the three older effects 53-55 fps with record 4.6-5.0 and
  wait 2.9-3.8. **So the gain is small, at most 1-2 fps, inside the noise between runs**; the
  reflections still take about 3 fps there and nothing elsewhere.
  What is left to take: the trace resolution (`WRC_RT_REFL_RES=2` instead of 3: about 0.3 ms of
  GPU time at the frame's end, a softer mirror); and, for every effect and for the lobby with
  effects off too, not waiting for the GPU at each frame's XFB copy (the thread could record the
  next frame meanwhile): a change to the renderer's frame hand-over, not to the reflections.
  `gxreplay <capture> --bench N` (new) replays a frame N more times in one renderer; its time
  per frame is mostly the replay's own overhead (about 150 ms), the renderer's breakdown line is
  the part to read.
- Live run visrefl7 (2026-11-14, 04_01, 4K / 60 fullscreen, all four effects, the stone-wall
  change and the cuts, no other game on the GPU at its start or end, 300 s): **"looked good"**
  (walls and frame rate). Median 58.6 fps over the 5-second intervals from 25 s on, lowest 48.7,
  8 of 55 intervals below 55 (run visrefl6 with two other games on the GPU: median about 56,
  lowest 38.9). No F5 / F9 / F12 pressed. Stays opt-in.
- Live runs visrefl8 / visrefl9 (2026-11-15, main's build after the merge, 04_01, 4K / 60
  fullscreen, all four effects plus the PC defaults frames in flight and frames shown when made,
  no other game on the GPU at start or end). visrefl8 reached the level only at 244 s: the
  scripted A presses ended before the level's intro movie, which then waited on its Continue
  screen (scripts for 04_01 now press until 43 s); its 56 s of play in the lobby held 58-60 fps.
  visrefl9, 270 s of play: **"looked good"**, median 59.8 fps over 5-second intervals, 7 of 54
  below 55: the pause menu (48 fps, the GPU at 17 ms per frame) and a firefight among the
  bookcases of a reading room (46-52 fps; the command processor's thread at its limit with
  about 175,000 scene triangles, ray tracing 1.5 ms of GPU time). Stays opt-in.
- Limits: only what has been in view at some time is kept; what moved or was removed since
  (a destroyed wall drawn as level geometry) stays for up to a minute; kept geometry is lit as
  it was when added; a level larger than the capacity loses its oldest parts.

Limits (stages 1 and 2):
- **Little reflects by default now.** Outside the few table entries only smooth painted level
  surfaces do, faintly and at flat angles. Visible reflections need the table filled in for each
  level (metal, polished floors, tiles), and glass needs blended draws to be handled at all.
- Level geometry is reflected once it has been in view (stage 2). Characters, props and doors
  are reflected only while the game draws them; what was never seen adds nothing.
- A reflection only adds light: a bright floor does not show a dark object's reflection.
- No temporal filter: the 4 x 4 pattern is fixed on the screen.
- Vertex normals only: bump maps do not ripple the reflection.
- Blended draws (glass, 02_01's panels) neither reflect nor show in reflections unless the hit is
  on screen; the weapon is not reflected; cut-outs do not reflect.
- Hits off screen miss the game's bump lighting, local lights and fog.
- The survey covers only the opening area of 12 levels (in 02_01 and 08_01 the player died early).

Known limits / for effects that may follow:
- The game culls to the view: geometry outside the frustum is not in the scene. AO rays are
  short so it barely shows; shadows and reflections of off-screen objects would be missing.
- The scene's materials are base texture x light texture x the TEV's gain (see the reflections);
  cut-outs have no texture alpha in the scene.
- The weapon is not in the scene (wanted for AO; reflections of it would need its pass added).
- No motion vectors and no world-space camera matrix: temporal accumulation would need the
  camera recovered from consecutive frames' matrices.
