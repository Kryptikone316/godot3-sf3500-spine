# godot3-sf3500-spine: the Godot 3 "spine" for the Datafrog SF3500

Stock Godot 3.x (3.3.4 and 3.5.3 are supported) plus two additions that let it run games on the SF3500, a handheld with
no GPU (32-bit MIPS32r2, TreeFrogUI): a **software 2D renderer** and an **`sf3500` platform** (display, sound and pad
through the device's own drivers, plus the pre-game settings screen). Games are separate repositories: each one holds
its own launcher scripts, notices, art and any game-specific engine changes, and pulls this repository in as a submodule.

Used by:
- [pocket-tactics-port](https://github.com/Kryptikone316/pocket-tactics-port): the first game, Godot 3.3.4 export. Its published build
  predates this repository (it carries an older copy of this code, pinned by its Ports Collection submission); it is being moved onto
  this repository, which also brings it to the 3.5.3 engine.
- [diver-down-port](https://github.com/Kryptikone316/diver-down-port): Godot 3.5.0 export, run on 3.5.3. Has its own `EXTRA_OVERLAY`
  (the dive ripple, drawn on the CPU) and pulls this repository in as `spine/`.
- [dome-romantik-port](https://github.com/Kryptikone316/dome-romantik-port): Godot 3.3.0 export, run on 3.5.3 (16:9 view fitted into
  a 640x360 frame, virtual mouse). Pulls this repository in as `spine/`.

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
- `overlay/platform/sf3500/os_sf3500.cpp` also reads two optional files next to the program: `game.ini` (settings-screen text and colours,
  the frame size, optional `fast_frame` for a Fast/Sharp choice; documented at the top of `launcher_menu.cpp`) and `keymap.ini`
  (documented in `os_sf3500.cpp`). Without them a game gets joypad events and a 640x480 frame.
- `patches/stock-godot-edits.patch`: three tiny edits to stock files (applies to both versions).
- `patches/speed-edits-<version>.patch`: less work for the CPU (sound mixing, canvas layers, timing log). `speed-edits-physics-3.5.3.patch`:
  an early return when a script sets a collision layer or mask to the value it already has, plus step timers for the log.
- `setup.sh <3.3.4|3.5.3> [tarball]`: unpacks stock Godot into `godot/`, applies the patch and the overlay, then a game's
  own `EXTRA_OVERLAY` directory and `EXTRA_PATCHES/*.patch` if given (the place for game-specific engine changes).
- `build.sh sf3500|host`: handheld build (needs `SF3500_TC`, the Codescape MIPS toolchain) or a native PC build for tests (`PYTHON` = python3 with SCons).
- `tools/`, `testproj/`, `docs/`: test helpers (fake device driver, scripted pad, screenshot and capture tools).

Version differences are handled inside the code with `#if VERSION_MAJOR == 3 && VERSION_MINOR >= 5`. The WebP module stays
enabled because Godot 3.4+ stores imported textures as lossless WebP.

## What it can and cannot run
It is a runner for 2D games, not for any Godot 3 game. There is no 3D, lighting, shader or filtering support. A game that uses
those needs a stand-in in its own repository (Diver Down draws its screen-warp shader on the CPU; its Light2D transition is a special
case in the renderer). The engine also has to be at least as new as the pack: a 3.3.4 engine refuses a 3.5 pack, and 3.0.x packs
(different script bytecode) need a 3.0 engine. A 3.5.3 build has opened packs made by 3.3.0, 3.3.4 and 3.5.0 so far. Each game is
tested one by one: a new game still needs a host run, a QEMU boot and a run on the device.

Test status: the 3.5.3 build is what Diver Down and Dome Romantik ship on. The 3.3.4 build is only checked for compiling and for
starting Pocket Tactics up to its intro.

## Licence
Additions: MIT (`LICENSE`). Godot: MIT, downloaded unmodified apart from `patches/`.
