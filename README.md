# godot3-sf3500: the Godot 3 "spine" for the Datafrog SF3500

Stock Godot 3.x (3.3.4 and 3.5.3 are supported) plus two additions that let it run games on the SF3500, a handheld with
no GPU (32-bit MIPS32r2, TreeFrogUI): a **software 2D renderer** and an **`sf3500` platform** (display, sound and pad
through the device's own drivers, plus the pre-game settings screen). Games are separate repositories: each one holds
its own launcher scripts, notices, art and any game-specific engine changes, and pulls this repository in.

Used by: [pocket-tactics-port](https://github.com/Kryptikone316/pocket-tactics-port) (a copy of this code for Godot 3.3.4,
pinned by PR #37 there; it will move to this repository later), Diver Down (3.5.3, in progress).

**This repository holds no game files.** The engine runs a game's own `.pck`, which each player supplies.

## Layout
- `overlay/drivers/sw/`: `RasterizerSW`: canvas rects, nine-patches, lines, polygons with vertex colours, circles, CPUParticles2D
  (multimesh), clip rects, nearest sampling, the GLES2 pixel-snapping rule, RGB565 output. No 3D, lights, shaders, filtering.
- `overlay/platform/sf3500/`: OS class, mixer-to-device audio, pad, settings screen (`launcher_menu.cpp`), `glue/` for the
  device display/sound/pad drivers (derived from TreeFrogUI's SF3000 patches).
- `patches/stock-godot-edits.patch`: three tiny edits to stock files (applies to both versions).
- `setup.sh <3.3.4|3.5.3> [tarball]`: unpacks stock Godot into `godot/`, applies the patch and the overlay, then a game's
  own `EXTRA_OVERLAY` directory and `EXTRA_PATCHES/*.patch` if given (the place for game-specific engine changes).
- `build.sh sf3500|host`: handheld build (needs `SF3500_TC`, the Codescape MIPS toolchain) or a native PC build for tests (`PYTHON` = python3 with SCons).
- `tools/`, `testproj/`, `docs/`: test helpers (fake device driver, scripted pad, screenshot and capture tools).

Version differences are handled inside the code with `#if VERSION_MAJOR == 3 && VERSION_MINOR >= 5`. The WebP module stays
enabled because Godot 3.4+ stores imported textures as lossless WebP.

## Licence
Additions: MIT (`LICENSE`). Godot: MIT, downloaded unmodified apart from `patches/`.
