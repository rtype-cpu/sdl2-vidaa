# sdl2-vidaa

SDL2 for Hisense VIDAA televisions: a screen driver and a sound driver for
[SDL 2.32.8](https://github.com/libsdl-org/SDL), plus a small patch that registers them. With it, an
ordinary SDL2 program (2D renderer or OpenGL ES, sound, remote control, game controller) can be built
on a PC and run full screen on the TV, at 1920x1080 or at a true 3840x2160: the driver can switch the
TV's graphics layer to 4K, one layer pixel per panel pixel, which the TV's own apps do not get.

It began as the layer under GZDoom in [vidaa-retro](https://github.com/rtype-cpu/vidaa-retro), a
collection of emulators and games built for the same TV, and is kept here on its own so that other
SDL2 programs can use it. vidaa-retro's GZDoom is built on this repository and is the larger example
of a program using it. Its benchmark, `tvcheck/tvbench.c`, is a small one: about 700 lines using only
SDL's 2D renderer.

> **Tested on one television only.** A Hisense 100U7 series (sold in Australia as 100U7SAU), VIDAA
> firmware V02.09.50U.Q0311, MediaTek chip, Mali-G57. The TV must already be rooted, which this project
> does not do; on the test TV that was done with [alvidaa](https://github.com/carteakey/alvidaa).
> Some mistakes in screen handling on this TV freeze the picture or panic the kernel until it is
> restarted. Use at your own risk.

## Thanks

- **[SDL](https://www.libsdl.org/)** by Sam Lantinga and the SDL contributors (zlib licence). Everything
  here is a small addition to their library.
- **[alvidaa](https://github.com/carteakey/alvidaa)** by carteakey, which gave root access to the TV in
  the first place.
- **[DirectFB](https://github.com/deniskropp/DirectFB)** by Denis Oliver Kropp and contributors
  (LGPL 2.1): the TV's graphics layer is DirectFB 1.4, and a few of its headers are in
  `directfb-headers/` so that the driver can be built.
- **[Zig](https://ziglang.org/)**, used as the cross compiler.

## What works

Measured with the test program in `test/` on the test TV:

| What | Result |
|---|---|
| Drivers picked by SDL on its own | video `vidaa`, audio `vidaa` |
| 2D renderer | SDL's `opengles2` renderer, 3840x2160 output |
| Frame rate with vsync asked for | 60.0 frames a second; longest wait between frames 18 and 21 ms in two 30 s runs, one wait of 57 ms in a third run |
| Sound | 48000 Hz stereo through the TV's shared output, no gaps in 30 s |
| Game controller | 8BitDo M30 2.4G found by SDL's own Linux joystick code and read as an SDL game controller; every button and direction checked by hand (C and Z arrive as the right and left triggers, the M30's Mode button as Guide) |
| Remote control (infrared) | OK and Back arrive as keyboard keys and the TV does not react behind the program; Back five times quickly closed a program that was ignoring everything. Arrows and OK were also used to move through GZDoom's menus. Home is mapped but was not pressed in these tests |

GZDoom 4.14.2 is built on this library and was played on the same TV from a Home-screen tile, with the
pad sent as keyboard keys: picture, sound and controls were confirmed on screen (see
[vidaa-retro's GZDoom notes](https://github.com/rtype-cpu/vidaa-retro/blob/main/gzdoom/README.md)).

## How it works

- **Screen.** The driver takes DirectFB layer 1, switches it to 3840x2160 (or leaves it at 1920x1080),
  and gives EGL from the TV's `libmali.so` the layer's own surface to draw into. There is one
  full-screen window; OpenGL ES 2 and 3 contexts work. The layer is put back to 1920x1080 when the
  video subsystem shuts down, at `exit()`, and on a crash signal.
- **Frame pacing.** Presenting a frame does not wait for the screen on this TV. With a swap interval of
  1 (`SDL_RENDERER_PRESENTVSYNC` or `SDL_GL_SetSwapInterval(1)`) the driver paces frames itself by the
  clock to 60 a second, the rate the TV refreshes its graphics layer at. With a swap interval of 0
  nothing is held back.
- **Sound.** ALSA, with `libasound.so.2` loaded at run time, so no ALSA headers are needed to build.
  The TV's shared output `tvavs` is used, so the TV's own sounds keep working.
- **Game controllers.** SDL's ordinary Linux joystick code. The patch makes it take each controller
  exclusively while it is open, because the TV's own menus read the same controller and would otherwise
  act on every press behind the program. A game-controller layout for the 8BitDo M30 2.4G is added.
- **Remote control.** The TV's remote, over Bluetooth or through the TV's infrared receiver, is taken
  for the program while it runs and sent to it as keyboard keys, so the TV's own interface does not
  also act on every press behind it. It is given back when the program exits or crashes.
  Under [alvidaa](https://github.com/carteakey/alvidaa)'s Lane 4 launcher (which gives its apps
  `ALVIDAA_APP_ID`) the remote is not taken: the launcher already holds back every key while an app
  runs, and it watches for Home through the TV's own key route, so pressing Home twice still closes
  the app. Volume and mute then reach the TV directly. `SDL_VIDAA_GRAB_REMOTE` overrides either way.
- **A way out that does not depend on the program.** Because the remote is taken, a program that hangs
  would leave the viewer with a remote that does nothing. A watcher thread inside the driver reads the
  remote: **pressing Back five times within 3 seconds** asks the program to quit, and if it is still
  there 2 seconds later the driver puts the screen back and ends it. Holding Back for 3 seconds does the
  same on remotes that report a held button; the test TV's infrared receiver reports a hold as one
  short press, which is why the five presses exist. Tell your users about it on screen.

## Settings

Environment variables:

| Variable | Effect |
|---|---|
| `SDL_VIDAA_MODE=1080` | Leave the graphics layer at 1920x1080 (the TV scales it up). Default is 3840x2160. Filling a 4K layer every frame is slow for 3D programs: GZDoom reached about 52 frames a second at best in 4K and 82 to 118 at 1080. |
| `SDL_VIDAA_PAD_KEYS=1` | Read the game controller in the video driver and send it as keyboard keys, for programs that only know a keyboard. Select + Start (the M30's Mode button) then asks the program to quit. SDL's joystick code then reports no controllers, so that it does not take the pad away from the driver. Only the M30's buttons are mapped (A Return, B Space, C left Shift, X Q, Y E, Z Tab, shoulders comma and full stop, Start Escape, direction pad arrows). Another controller can be taught: if `/APPS/vidaa-retro/pad.txt` exists (vidaa-retro's `padsetup` program writes it), the controller it names is first turned into the M30's codes. |
| `SDL_VIDAA_KEEP_ALPHA=1` | Leave the picture's alpha as the program drew it. By default the driver sets alpha to 1 over the whole picture just before presenting, because the TV blends its graphics layer over the video plane and anything drawn with alpha 0 would show black (GZDoom's sky did). |
| `SDL_VIDAA_GRAB_REMOTE=0` or `1` | `0` leaves the remote shared with the TV, `1` takes it for the program alone. Default: taken, except under alvidaa's Lane 4 launcher (`ALVIDAA_APP_ID` set). |
| `SDL_VIDAA_STATS=1` | Every 300 frames, print the frame rate, how long presenting takes, the longest wait between two frames and how many waits were over 50 ms. Also prints the code of every key the remote sends. |
| `SDL_VIDAA_NO_GPU=1` | A test switch: refuse to load the GPU driver, to see how a program behaves on a TV whose GPU cannot be used. |
| `SDL_VIDAA_SOFT_HIDDEN=1` | A test switch: when drawing without the GPU, do everything except make the window visible. A safe first run on an unknown TV. |

SDL hint: `SDL_VIDAA_GRAB_CONTROLLERS=0` stops controllers being taken exclusively.

### Settings file

A viewer can change these settings without changing how the program is started, for example to
use `mode=1080` when a program is too slow in 4K. The driver reads `sdl-vidaa.ini` beside the
program, then in `$HOME`, then from the path in `SDL_VIDAA_CONFIG`; a later file wins over an
earlier one, and the files win over the environment, so they also change a package's own defaults
(such as the `env` of an alvidaa `app.json`). Under alvidaa's Lane 4 launcher, `$HOME` is the app's
folder.

```ini
# one setting a line, with or without the SDL_VIDAA_ prefix
mode = 1080
stats = 1
# an empty value removes a setting the program was started with
pad_keys =
```

Only the driver's own `SDL_VIDAA_` settings can be set this way. Each one read is written to the
program's log.

## Building

On a PC (Windows was used; the script also writes Unix wrappers, which are untested):

```sh
git clone --depth 1 --branch release-2.32.8 https://github.com/libsdl-org/SDL.git
python build.py --sdl SDL --zig <path to zig>
```

`build.py` copies `src/` into the SDL tree, applies `patch/sdl-2.32.8-vidaa.patch`, builds a static
SDL2 with CMake and Ninja for 32-bit ARM hard float with glibc 2.31 (what the TV's programs use), and
installs it into `prefix/`. It then builds `vidaa_test`. Needs Python 3, Zig (0.17.1 was used), CMake,
Ninja and git.

To build your own program against it:

```sh
zig cc -target arm-linux-gnueabihf.2.31 -mcpu=cortex_a73 -O2 -D_REENTRANT -Iprefix/include/SDL2 \
    yourprogram.c prefix/lib/libSDL2.a -o yourprogram -lm -ldl -lpthread -lrt
```

`prebuilt/` has the library, its headers and the test program as built for the test TV.

## Running on the TV

Programs only run from under `/APPS` (SELinux is enforcing), and need the TV's library path, which can
be taken from a running system program:

```sh
pid=$(grep -l "^SystemUI" /proc/[0-9]*/comm | head -1 | sed 's#/proc/##; s#/comm##')
export LD_LIBRARY_PATH=$(sed 's/\x00/\n/g' /proc/$pid/environ | grep '^LD_LIBRARY_PATH=' | sed 's/^[^=]*=//')
cd /APPS/sdltest && ./vidaa_test 30
```

`vidaa_test` shows a bar sweeping across the screen once a second and squares for the controller's
buttons, plays a tone and then a tick every second, and writes what it found to `vidaa-test.log`. It
ends after the given number of seconds, or on Back or Home on the remote.

## Files

| File | What |
|---|---|
| `src/video/vidaa/SDL_vidaavideo.c` | The screen driver, with the remote control and the pad-as-keys option |
| `src/audio/vidaa/SDL_vidaaaudio.c` | The sound driver |
| `patch/sdl-2.32.8-vidaa.patch` | Registers both drivers in SDL (`-DSDL_VIDAA=ON`), takes controllers exclusively, adds the M30 layout |
| `directfb-headers/` | The DirectFB 1.4.2 headers the screen driver needs (LGPL 2.1, see the folder) |
| `build.py` | Builds everything |
| `test/vidaa_test.c` | The test program |
| `prebuilt/` | Built library, headers and test program |

## Known limits

- One TV, one firmware version. Nothing here has been tried on any other model.
- 60 Hz only: programs draw into the TV's graphics layer, which is refreshed at 60 Hz whatever the
  panel can do. Pacing is by the clock, not by the screen's refresh, so an occasional repeated or
  skipped frame is possible; none was noticed.
- When a program exits, the driver empties the picture, so that the last frame does not stay on the
  screen, and then sets the layer's size again, which makes the TV's own interface draw itself.
  (Without that a program started over SSH leaves a black screen until Home is pressed.)
  `SDL_VIDAA_REDRAW=0` turns the second step off.
- **Drawing without the GPU works, but is second best.** `SDL_GetWindowSurface` and SDL's software
  renderer are supported for TVs whose GPU cannot be used and for programs that only draw in memory.
  The picture is copied into a DirectFB window of the driver's own, which the TV's compositor shows.
  On the test TV with the GPU switched off, a full 1920x1080 screen ran at about 44 frames a second
  (61 with the window hidden), against a steady 60 with room to spare through the GPU. It needs
  `SDL_VIDAA_MODE=1080`, and it cannot be mixed with OpenGL in the same window.
- **It depends on one firmware's internals.** The TV only shows a window whose surface has a private
  "shared" bit set, and the driver sets it by hand at a position found on firmware V02.09.50U.Q0311.
  It first checks that the word there holds a value seen on that firmware; if not, it refuses, writes
  nothing, and `SDL_GetWindowSurface` fails with an error saying so. On another firmware expect that
  refusal, not a picture.
- **Never copy pixels into the layer's own surface.** The layer's memory is protected on the test TV:
  the first touch gives a kernel panic ("MIUP hit") and a restart.
- One window, full screen. No mouse, no text input, no screen-mode list beyond the layer's size.
- Only the 8BitDo M30 2.4G has a controller layout added here; other pads depend on SDL's own list.
- Not for SDL3, and not offered to the SDL project: it depends on one TV's private set-up.
- In the screen driver, never call DirectFB's `TestConfiguration`, never take the layer exclusively at
  3840x2160, never ask for a buffer mode, and never lock the layer's surface to write pixels into it:
  each froze the picture or panicked the kernel.

## Contributing

Pull requests that make the drivers work on another VIDAA model or firmware are welcome. Say which
model and firmware you tested on, keep what is specific to your TV behind a check for it, and do not
loosen the checks that guard the firmware-specific steps. Reports from other TVs, working or not, are
useful too: open an issue with the TV's model, its firmware and what `vidaa_test` printed.

## How this was made: AI use

In the interest of transparency: **the drivers, patch, build script, test program and this page were
written by an AI assistant**, Anthropic's Claude (through Claude Code), working with the TV's owner,
who set the goals and did the testing that needs a person watching the screen. The code has been
tested by use on one TV, as this page describes. It has not had an independent review by an
experienced developer; read it with that in mind before running it as root on your own TV. SDL itself
is its authors' work, used under its licence. Corrections and reviews are welcome.

## Licence

The drivers, patch, build script and test program are under the zlib licence, the same as SDL: see
`LICENSE`, and `NOTICE` for which files it covers. The headers in `directfb-headers/` are DirectFB's,
under the LGPL 2.1.
