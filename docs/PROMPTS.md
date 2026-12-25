# Button pictures and the controls map

## Button pictures (`WRC_PROMPTS`, a PC default since 2026-12-25)

The game's menus and hints show Wii Remote / Nunchuk buttons. In windowed runs (`WRC_PROMPTS=0` off; headless runs need `=1`) they show what the player holds:
keyboard and mouse, Xbox or PlayStation, following the device used last (`WRC_PROMPTS_DEVICE=keyboard | xbox |
playstation` fixes one; `flip` is a test aid, 5 s each).

- **What the game draws:** the Scaleform UI draws each button as one textured rectangle with two small CMPR
  textures: the colours, and a mask with the coverage in green. Buttons are 32 x 32, motions 64 x 64. Masks are
  shared between pictures (A and 1, + and -), so a picture is recognised by its **colours**.
- **Table** (`runtime/gpu/prompts.cpp`): 15 content hashes (hashes only, nothing from the disc): A, B, 1, 2, +
  (two versions), -, Z, C, D-pad, stick, swing, thrust, Nunchuk shake and twist.
- **Replacement:** drawn at run time (shapes and Windows' Bahnschrift) at 8 times the size. `swap_prompt` in
  `runtime/gpu/renderer.cpp` puts it in after a draw's textures are resolved; nothing else about the draw changes.
- **In gameplay a picture shows its action's binding** (`runtime/input/bindings.h`): A is Jump, so Space or the
  pad's A; rebinding changes the picture. In menus A is the left mouse button / A, B is Esc / B, Minus is
  Backspace / X, and the others show what sends them in menus (`menu_binding`, docs/INPUT.md "In menus"): Z is 1 / LT / L2.
  `shown_inputs` in prompts.cpp names the input; `--selftest menus` checks that each one sends its button.
- Not replaced: pictures of the whole Wii Remote or Nunchuk (the strap and "A Nunchuk is required" screens, the
  Home menu, the Controller Layout page) and the words in texts.

Checks: `conduit --headless --selftest prompts` writes every icon as PNG; `WRC_PROMPTS=1 gxreplay <cap>
[--gameplay]` shows them in a captured frame; `WRC_DEV_INSTRUCTION=<text id>:<seconds>[,...]` shows a game text
in the HUD's instruction line, as a crate does (Platform-Wii-53, -52, -1, -50 hold button tokens).

## Controls map (F1)

F1 (left stick click on a controller) shows / hides a panel with the current bindings for the device used last;
the game goes on underneath. `runtime/input/controls_overlay.cpp` draws it with GDI; the Vulkan presenter blends
it in a compute pass (`runtime/gpu/overlay_vk.cpp`), the GDI window with AlphaBlend. It is not in screenshots or
captures of the game's picture. F2 now frees / captures the mouse (F1 did before).
Check: `--selftest controls` (pages at 1080 and 2160 lines as PNG).
