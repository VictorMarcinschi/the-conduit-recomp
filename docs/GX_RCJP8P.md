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

Known limits / for effects that may follow:
- The game culls to the view: geometry outside the frustum is not in the scene. AO rays are
  short so it barely shows; shadows and reflections of off-screen objects would be missing.
- The scene's materials are base texture + channel colour only (no later TEV stages), and
  cut-outs have no texture alpha in the scene.
- The weapon is not in the scene (wanted for AO; reflections of it would need its pass added).
- No motion vectors and no world-space camera matrix: temporal accumulation would need the
  camera recovered from consecutive frames' matrices.
