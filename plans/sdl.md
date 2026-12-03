# SDL2 native desktop frontend

## Implemented

tools/iphone1_sdl.c is a native host frontend for the portable C emulator core.
It creates a real SDL2 desktop window and does not host the website, use WebKit,
or load the JavaScript/WebAssembly emulator.

The frontend restores the bundled OS 1.0 full-machine checkpoint into the M68
hardware model, reads the 320×480 RGB framebuffer using
s5l_clcd_scanout(), and sends mouse input through s5l8900_set_touch().
Keyboard controls reach the same modeled physical buttons as the browser
frontend. Guest execution stays on the main thread in bounded slices; SDL events,
rendering, and audio are serviced between slices.

F5 saves paired machine snapshot and sparse NAND media into a new generation.
The app switches its current-save pointer only after both files are complete,
and retains the previous generation. F9 reloads the current generation. The app
also saves on exit. F12 writes a bitmap screenshot to the Desktop. Space pauses
or resumes the guest.

SDL2 is optional for ordinary native builds. When present, CMake builds
iphone1_sdl; CI builds pinned SDL2 source statically for the macOS app so the
downloaded .app does not require an SDL2 installation.

## Input mapping

- Left mouse down/move/up → native 320×480 guest touchscreen coordinates.
- Escape/H = Home; P = Sleep/Hold; Up/Down = volume.
- R toggles the modeled ringer switch; Q quits.
- F5 saves; F9 restores; F12 captures a BMP; Space pauses/resumes.
- Touch releases observe a 20 ms minimum guest-time hold; physical button
  presses observe a 100 ms guest-time hold before release.

## Verification

The macOS build job runs the packaged executable's --self-test mode against
the exact checkpoint inside the future app bundle. That test:

1. Initializes the native M68 board and restores the full-machine snapshot.
2. Reads the emulated CLCD framebuffer and rejects a missing or blank 320×480 frame.
3. Exercises touchscreen down/up and physical Home-button input.
4. Saves and restores paired sparse NAND media and machine snapshot files.
5. Resumes guest CPU execution after restoring the pair.

The Linux native test suite continues to run in the same workflow. The browser
build and its tests remain separate and unchanged.
