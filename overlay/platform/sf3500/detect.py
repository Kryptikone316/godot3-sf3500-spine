import os
import platform
import sys

# SF3500 (Datafrog, HiChip HC16xx MIPS32r2): software-rendered Godot 3.3.4, no GL, no X11.
# Based on platform/server/detect.py.


def is_active():
    return True


def get_name():
    return "SF3500"


def get_program_suffix():
    return "sf3500"


def can_build():
    if os.name != "posix":
        return False
    return True


def get_opts():
    from SCons.Variables import BoolVariable

    return [
        BoolVariable("use_static_cpp", "Link libgcc and libstdc++ statically", True),
        BoolVariable("debug_symbols", "Add debugging symbols to release/release_debug builds", False),
    ]


def get_flags():
    return []


def configure(env):
    if env["target"] == "release":
        if env["optimize"] == "speed":
            env.Prepend(CCFLAGS=["-O2"])
        elif env["optimize"] == "size":
            env.Prepend(CCFLAGS=["-Os"])
        if env["debug_symbols"]:
            env.Prepend(CCFLAGS=["-g2"])
    elif env["target"] == "release_debug":
        env.Prepend(CCFLAGS=["-O2"])
        env.Prepend(CPPDEFINES=["DEBUG_ENABLED"])
        if env["debug_symbols"]:
            env.Prepend(CCFLAGS=["-g2"])
    elif env["target"] == "debug":
        env.Prepend(CCFLAGS=["-g3"])
        env.Prepend(CPPDEFINES=["DEBUG_ENABLED"])

    is64 = sys.maxsize > 2 ** 32
    if env["bits"] == "default":
        env["bits"] = "64" if is64 else "32"

    env.Append(CCFLAGS=["-pipe", "-fno-strict-aliasing"])
    env.Append(LINKFLAGS=["-pipe"])

    # Everything bundled (freetype pulls libpng and zlib with it).
    env["builtin_freetype"] = True
    env["builtin_libpng"] = True
    env["builtin_zlib"] = True

    env.Prepend(CPPPATH=["#platform/sf3500"])
    env.Append(CPPDEFINES=["SF3500_ENABLED", "UNIX_ENABLED"])

    env.Append(LIBS=["pthread", "dl"])
    # mips32 has no 64-bit atomics; libgcc's libatomic provides them (shared, must be PIC; the port ships libatomic.so.1)
    if env["arch"] == "mips":
        env.Append(LIBS=["atomic"])

    if env["use_static_cpp"]:
        env.Append(LINKFLAGS=["-static-libgcc", "-static-libstdc++"])
