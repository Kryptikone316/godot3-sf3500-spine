#!/bin/bash
# usage: ./build.sh sf3500|host [extra scons args]
#   sf3500: handheld build (32-bit MIPS32r2, hard float). Needs the Codescape MIPS toolchain (gcc 6.3, glibc 2.20 sysroot):
#           SF3500_TC=<toolchain root, the folder that has bin/mips-mti-linux-gnu-gcc and mipsel-buildroot-linux-gnu/sysroot>
#   host:   native x86-64 build of the same platform for tests (fake display/audio, screenshots, scripted pad)
# PYTHON must be a python3 with SCons installed (default: python3). Output: godot/bin/
# PT_PGO=generate|use (sf3500): profile-guided build. Build with "generate", play the game with that binary (qemu-user
# on the build machine will do; the counts are written next to the object files when it exits), then build with "use".
set -e
cd "$(dirname "$0")"
W=$PWD
MODE=${1:-sf3500}; shift || true
PY=${PYTHON:-python3}
cd godot
# webp stays on: 3.4 and later store imported 2D textures as lossless WebP
MODS=""
for m in bmp bullet camera csg cvtt dds denoise enet etc fbx gdnative gridmap hdr jpg jsonrpc lightmapper_cpu mbedtls minimp3 mobile_vr mono ogg opensimplex opus pvr raycast recast squish svg tga theora tinyexr upnp vhacd visual_script vorbis webm webrtc websocket webxr xatlas_unwrap; do MODS="$MODS module_${m}_enabled=no"; done
COMMON="platform=sf3500 tools=no target=release disable_3d=yes warnings=no optimize=speed debug_symbols=no deprecated=no"
if [ "$MODE" = host ]; then
    exec $PY -m SCons $COMMON bits=64 arch=x86_64 $MODS -j${JOBS:-8} "$@"
fi
: "${SF3500_TC:?set SF3500_TC to the toolchain root}"
SYSROOT=$SF3500_TC/mipsel-buildroot-linux-gnu/sysroot
ARCH="-mips32r2 -mtune=74kc -mhard-float -EL --sysroot=$SYSROOT"
case "${PT_PGO:-}" in
    "") ;;
    generate) find . -name "*.gcda" -delete; ARCH="$ARCH -fprofile-generate" ;;
    use) ARCH="$ARCH -fprofile-use -fprofile-correction" ;;
    *) echo "PT_PGO is generate or use" >&2; exit 1 ;;
esac
# scons calls plain ar/ranlib/strip: point those names at the cross tools
mkdir -p "$W/build-tools"
for t in ar nm objdump ranlib strip; do ln -sf "$SF3500_TC/bin/mips-mti-linux-gnu-$t" "$W/build-tools/$t"; done
export PATH=$W/build-tools:$PATH
exec $PY -m SCons $COMMON bits=32 arch=mips minizip=yes use_lto=no \
  CC=$SF3500_TC/bin/mips-mti-linux-gnu-gcc CXX=$SF3500_TC/bin/mips-mti-linux-gnu-g++ LINK=$SF3500_TC/bin/mips-mti-linux-gnu-g++ \
  CCFLAGS="$ARCH" LINKFLAGS="$ARCH" $MODS -j${JOBS:-8} "$@"
