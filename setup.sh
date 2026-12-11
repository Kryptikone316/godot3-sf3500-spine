#!/bin/bash
# Prepare godot/: stock Godot (3.3.4-stable or 3.5.3-stable) + this repository's additions (overlay/) + the small
# edits to stock files (patches/), then optionally a game's own overlay and patches.
# usage: ./setup.sh <godot version> [godot tarball]
#   env: EXTRA_OVERLAY=dir   files copied over godot/ after the overlay (a game's own changes)
#        EXTRA_PATCHES=dir   *.patch files applied (patch -p1) after that
set -eu
cd "$(dirname "$0")"
VER=${1:?usage: ./setup.sh 3.3.4|3.5.3 [godot-<ver>-stable.tar.gz]}
case "$VER" in 3.3.4|3.5.3) ;; *) echo "supported Godot versions: 3.3.4, 3.5.3" >&2; exit 1;; esac
[ ! -e godot ] || { echo "godot/ already exists; remove it first to start again" >&2; exit 1; }
# SHA-256 of the GitHub archives of the stable tags (both checked against a fresh download on 2026-12-10)
case "$VER" in
    3.3.4) GODOT_SHA256=4e3a4baa60b196db1d0109cfd6c32f0f1126d0ead466ae8bd1f16557ea6b9bf0;;
    3.5.3) GODOT_SHA256=643366a288fc529564d8bb42a42093d72071c8186f57ff03cae6d5929f81bd1d;;
esac
TAR=${2:-}
if [ -z "$TAR" ]; then
    TAR=dl/godot-$VER-stable.tar.gz
    mkdir -p dl
    [ -f "$TAR" ] || curl -L -o "$TAR" https://github.com/godotengine/godot/archive/refs/tags/$VER-stable.tar.gz
fi
echo "$GODOT_SHA256  $TAR" | sha256sum -c - >/dev/null || { echo "$TAR does not match the pinned SHA-256 of Godot $VER-stable" >&2; exit 1; }
mkdir godot
tar xzf "$TAR" -C godot --strip-components=1
[ -f godot/platform/server/detect.py ] || { echo "that does not look like the Godot source" >&2; exit 1; }
patch -d godot -p1 < patches/stock-godot-edits.patch
patch -d godot -p1 < "patches/speed-edits-$VER.patch"   # less work for the CPU: sound, canvas layers, timing log
[ ! -f "patches/speed-edits-physics-$VER.patch" ] || patch -d godot -p1 < "patches/speed-edits-physics-$VER.patch"   # 3.5.3 only: no pair re-check when a layer or mask is set to the value it has
cp -r overlay/. godot/
cp godot/platform/server/logo.png godot/platform/sf3500/logo.png   # the platform needs a logo file; reuse stock Godot's
if [ -n "${EXTRA_OVERLAY:-}" ]; then cp -r "$EXTRA_OVERLAY"/. godot/; fi
if [ -n "${EXTRA_PATCHES:-}" ]; then for p in "$EXTRA_PATCHES"/*.patch; do [ -f "$p" ] && patch -d godot -p1 < "$p"; done; fi
echo "godot/ ready (Godot $VER). Build with ./build.sh sf3500 (handheld) or ./build.sh host (PC, for tests)"
