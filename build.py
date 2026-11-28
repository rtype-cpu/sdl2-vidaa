"""Builds SDL2 with the VIDAA TV drivers, and the test program.

    python build.py --sdl <SDL2 2.32.8 source folder> [--zig <zig executable>] [--jobs N]

What it does:
  1. Puts the drivers into the SDL tree (src/video/vidaa, src/audio/vidaa) and applies
     patch/sdl-2.32.8-vidaa.patch if it has not been applied yet.
  2. Configures SDL with CMake and Ninja for the TV (32-bit ARM, hard float, glibc 2.31, Cortex-A73),
     with Zig as the cross compiler, static library only, everything desktop switched off.
  3. Installs it into ./prefix (include/SDL2, lib/libSDL2.a) and builds ./vidaa_test.

Needs: Python 3, Zig (0.17.1 was used), CMake and Ninja (`pip install cmake ninja` is enough), git.
"""
import argparse
import os
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
a = argparse.ArgumentParser()
a.add_argument("--sdl", required=True, help="SDL2 source folder, release-2.32.8")
a.add_argument("--zig", default=shutil.which("zig") or "zig")
a.add_argument("--jobs", default=None)
args = a.parse_args()
SDL = os.path.abspath(args.sdl)
ZIG = os.path.abspath(args.zig) if os.path.exists(args.zig) else args.zig
TARGET = ["-target", "arm-linux-gnueabihf.2.31", "-mcpu=cortex_a73"]


def run(cmd, cwd=None, what=None):
    r = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, errors="replace")
    if r.returncode:
        lines = (r.stdout + r.stderr).splitlines()
        shown = [l for l in lines if "error" in l.lower() or "FAILED" in l] or lines[-25:]
        print("\n".join(l[:240] for l in shown[:40]))
        raise SystemExit((what or cmd[0]) + " failed")
    return r.stdout


# 1. drivers and patch
for part in ("video", "audio"):
    dst = os.path.join(SDL, "src", part, "vidaa")
    os.makedirs(dst, exist_ok=True)
    src = os.path.join(HERE, "src", part, "vidaa")
    for name in os.listdir(src):
        shutil.copyfile(os.path.join(src, name), os.path.join(dst, name))
if "VIDAA_bootstrap" not in open(os.path.join(SDL, "src", "video", "SDL_video.c"), encoding="utf-8", errors="replace").read():
    run(["git", "apply", "--ignore-whitespace", os.path.join(HERE, "patch", "sdl-2.32.8-vidaa.patch")], cwd=SDL, what="applying the patch")
    print("patch applied")
else:
    print("patch already applied")

# 2. compiler wrappers and toolchain file (made here so that no path is fixed in the repository)
build = os.path.join(HERE, "build")
os.makedirs(build, exist_ok=True)
windows = os.name == "nt"
wrap = {}
for name, tool in (("zcc", ["cc"] + TARGET), ("zcxx", ["c++"] + TARGET), ("zar", ["ar"]), ("zranlib", ["ranlib"])):
    path = os.path.join(build, name + (".cmd" if windows else ""))
    if windows:
        open(path, "w", newline="\r\n").write('@echo off\n"%s" %s %%*\n' % (ZIG, " ".join(tool)))
    else:
        open(path, "w", newline="\n").write('#!/bin/sh\nexec "%s" %s "$@"\n' % (ZIG, " ".join(tool)))
        os.chmod(path, 0o755)
    wrap[name] = path.replace("\\", "/")
toolchain = os.path.join(build, "tv.cmake")
open(toolchain, "w", newline="\n").write(
    "set(CMAKE_SYSTEM_NAME Linux)\nset(CMAKE_SYSTEM_PROCESSOR arm)\n"
    'set(CMAKE_C_COMPILER "%s")\nset(CMAKE_CXX_COMPILER "%s")\nset(CMAKE_ASM_COMPILER "%s")\n'
    'set(CMAKE_AR "%s")\nset(CMAKE_RANLIB "%s")\n'
    "set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)\nset(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)\n"
    "set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)\nset(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)\n"
    % (wrap["zcc"], wrap["zcxx"], wrap["zcc"], wrap["zar"], wrap["zranlib"]))

prefix = os.path.join(HERE, "prefix").replace("\\", "/")
sdl_build = os.path.join(build, "sdl")
os.makedirs(sdl_build, exist_ok=True)
off = ("SHARED TEST X11 WAYLAND KMSDRM RPI VIVANTE DIRECTFB VULKAN OPENGL PULSEAUDIO PIPEWIRE ALSA JACK OSS SNDIO ESD "
       "ARTS NAS DBUS IBUS LIBUDEV HIDAPI SENSOR LIBSAMPLERATE DISKAUDIO").split()
cmake = [sys.executable, "-m", "cmake"] if shutil.which("cmake") is None else ["cmake"]
ninja = shutil.which("ninja")
config = cmake + ["-G", "Ninja", "-DCMAKE_TOOLCHAIN_FILE=" + toolchain.replace("\\", "/"), "-DCMAKE_BUILD_TYPE=Release",
                  "-DCMAKE_INSTALL_PREFIX=" + prefix, "-DSDL_STATIC=ON", "-DSDL_OPENGLES=ON", "-DSDL_VIDAA=ON",
                  # the prefix maps keep this PC's folder names out of the built library
                  "-DCMAKE_C_FLAGS=-I\"%s\" -w -g0 -ffile-prefix-map=%s=SDL -ffile-prefix-map=%s=sdl2-vidaa"
                  % (os.path.join(HERE, "directfb-headers").replace("\\", "/"), SDL.replace("\\", "/"), HERE.replace("\\", "/"))]
config += ["-DSDL_%s=OFF" % o for o in off]
if ninja:
    config.append("-DCMAKE_MAKE_PROGRAM=" + ninja.replace("\\", "/"))
run(config + [SDL.replace("\\", "/")], cwd=sdl_build, what="configuring SDL")
run(cmake + ["--build", ".", "--target", "install"] + (["-j", args.jobs] if args.jobs else []), cwd=sdl_build, what="building SDL")
print("SDL2 installed into", prefix)

# 3. the test program
test = os.path.join(HERE, "vidaa_test")
run([ZIG, "cc"] + TARGET + ["-O2", "-s", "-w", "-D_REENTRANT", "-ffile-prefix-map=%s=sdl2-vidaa" % HERE.replace("\\", "/"),
"-I" + os.path.join(prefix, "include", "SDL2"),
                              os.path.join(HERE, "test", "vidaa_test.c"), os.path.join(prefix, "lib", "libSDL2.a"),
                              "-o", test, "-lm", "-ldl", "-lpthread", "-lrt"], what="building the test program")
print("built", test, os.path.getsize(test), "bytes")
