# Echolocation (.levipack for LeviLauncher)

The world goes black (your arm and the hotbar stay visible). Tap the SCAN button and white dots sweep
outwards from the middle of the screen along the edges of what you see.

- Upper round button (right edge): black world ON / OFF (starts OFF)
- Lower round button (right edge): SCAN

Singleplayer, client side only. Uses a GL hook (eglSwapBuffers), no game addresses needed.

## Build
Push to GitHub, open the Actions tab, run "Build LeviPack", download the `Echolocation-levipack` artifact.
(A tag like `v0.1.0` also publishes the .levipack on the release.)

## Tune the look
Top of the fragment shader in `src/Echolocation.cpp`:
`ARM_A`, `ARM_B`, `ARM_R` (area kept for the arm), `HOTBAR` (area kept for the hotbar),
`EDGE_THR` (lower = more dots), `DOT_ROWS` (dot size).
Button positions: `btnX`, `togY`, `scanY`, `btnR`.
