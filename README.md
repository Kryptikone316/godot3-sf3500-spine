# godot3-sf3500-spine: the Godot 3 "spine" for the Datafrog SF3500

Stock Godot 3.x (3.3.4 and 3.5.3 are supported) plus two additions that let it run games on the SF3500, a handheld with
no GPU (32-bit MIPS32r2, TreeFrogUI): a **software 2D renderer** and an **`sf3500` platform** (display, sound and pad
through the device's own drivers, plus the pre-game settings screen). Games are separate repositories: each one holds
its own launcher scripts, notices, art and any game-specific engine changes, and pulls this repository in as a submodule.

Used by: [pocket-tactics-port](https://github.com/Kryptikone316/pocket-tactics-port) (an older copy of this code for Godot 3.3.4,
pinned by its own port submission; it will move to this repository later) and
[diver-down-port](https://github.com/Kryptikone316/diver-down-port) (Godot 3.5.3, pulls this repository in as `spine/`) and
[dome-romantik-port](https://github.com/Kryptikone316/dome-romantik-port) (Godot 3.5.3, a 1920x1080 game shown in a 640x360 frame).

**This repository holds no game files.** The engine runs a game's own `.pck`, which each player supplies.

## Layout
- `overlay/drivers/sw/`: `RasterizerSW`: canvas rects, nine-patches, lines, polygons with vertex colours, circles, CPUParticles2D
  (multimesh), clip rects, nearest sampling, the GLES2 pixel-snapping rule, RGB565 output. No 3D, lights, shaders, filtering.
- `overlay/platform/sf3500/`: OS class, mixer-to-device audio, pad, settings screen (`launcher_menu.cpp`), `glue/` for the
  device display/sound/pad drivers (derived from TreeFrogUI's SF3000 patches).
- `overlay/platform/sf3500/node_overrides.cpp`: optional `nodes.ini` / `medium.ini` / `light.ini` next to the program: property
  changes, instance limits (`max_alive`), `keep` (preload a resource) and `add_script` for named nodes and scenes of a game
  that cannot be edited (the game's file is never changed). Besides node properties it can set properties of a resource file
  (`res://gui/font.tres : size = 42`) and of children inside a scene (`res://a.tscn::Child/Path : margin_top = -64`).
  `profiler.cpp`: the `debug` file's sampling profiler.
- `keymap.ini` (a game's button-to-key map) also takes a **virtual mouse** for games that need a pointer: `mouse_hold=l1,r1`
  (while held, the D-pad moves an arrow drawn into the frame), `mouse_left=a`, `mouse_right=b`, `mouse_speed=`. Buttons that map
  to the same key press it once (merged by key, never a second press). A game whose base size is 16:9 is fitted into the frame
  (`frame=640x360` in `game.ini`).
- `patches/stock-godot-edits.patch`: three tiny edits to stock files (applies to both versions).
- `patches/speed-edits-<version>.patch`: less work for the CPU (sound mixing, canvas layers, timing log). `speed-edits-physics-3.5.3.patch`:
  an early return when a script sets a collision layer or mask to the value it already has, plus step timers for the log.
- `setup.sh <3.3.4|3.5.3> [tarball]`: unpacks stock Godot into `godot/`, applies the patch and the overlay, then a game's
  own `EXTRA_OVERLAY` directory and `EXTRA_PATCHES/*.patch` if given (the place for game-specific engine changes).
- `build.sh sf3500|host`: handheld build (needs `SF3500_TC`, the Codescape MIPS toolchain) or a native PC build for tests (`PYTHON` = python3 with SCons).
- `tools/`, `testproj/`, `docs/`: test helpers (fake device driver, scripted pad, screenshot and capture tools).

Version differences are handled inside the code with `#if VERSION_MAJOR == 3 && VERSION_MINOR >= 5`. The WebP module stays
enabled because Godot 3.4+ stores imported textures as lossless WebP.

## Licence
Additions: MIT (`LICENSE`). Godot: MIT, downloaded unmodified apart from `patches/`.
