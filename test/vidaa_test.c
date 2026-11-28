/* A small test of SDL2 on a VIDAA TV: picture, sound, remote and game controller.
 *
 *   vidaa_test [seconds]        (default 20)
 *
 * Picture: a white bar sweeps across the screen once a second (it should move evenly), and a row of
 * squares lights up for the buttons held on the first controller: the first 15 are SDL's game-controller
 * buttons if SDL has a layout for the pad, otherwise the pad's raw buttons. Four squares above them show
 * the direction pad or stick, two below them the left and right triggers. Sound: a one-second tone at the start, then a short tick every second.
 * It ends after the given time, on the Escape key (Back on the TV's remote), or on a quit request (Home
 * on the remote). Everything it learns is written to vidaa-test.log in the current folder.
 *
 * Uses only SDL's ordinary 2D renderer, sound callback and input calls: nothing specific to the TV.
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "SDL.h"

static FILE *out;
static unsigned long sound_pos;
static int sound_rate = 48000;

static void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (out) { vfprintf(out, fmt, ap); fputc('\n', out); fflush(out); }
    va_end(ap);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static void on_sound(void *user, Uint8 *stream, int len)
{
    Sint16 *s = (Sint16 *)stream;
    int frames = len / 4, i;
    (void)user;
    for (i = 0; i < frames; i++, sound_pos++) {
        unsigned long in_second = sound_pos % (unsigned long)sound_rate;
        double v = 0;
        if (sound_pos < (unsigned long)sound_rate)                       /* the opening tone, 440 Hz */
            v = sin(sound_pos * 2.0 * 3.14159265 * 440.0 / sound_rate) * 0.15;
        else if (in_second < (unsigned long)sound_rate / 40)             /* then a tick, 880 Hz for 25 ms */
            v = sin(in_second * 2.0 * 3.14159265 * 880.0 / sound_rate) * 0.15;
        s[i * 2] = s[i * 2 + 1] = (Sint16)(v * 32767);
    }
}

static void square(SDL_Renderer *r, int x, int y, int size, int lit)
{
    SDL_Rect q = { x, y, size, size };
    SDL_SetRenderDrawColor(r, lit ? 90 : 40, lit ? 230 : 50, lit ? 120 : 70, 255);
    SDL_RenderFillRect(r, &q);
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 20, w = 0, h = 0, i, running = 1, frames = 0, in_second = 0;
    SDL_Window *win;
    SDL_Renderer *ren;
    SDL_RendererInfo info;
    SDL_AudioSpec want, got;
    SDL_AudioDeviceID dev;
    SDL_GameController *pad = NULL;
    SDL_Joystick *joy = NULL;
    Uint64 start, mark, freq;
    double longest = 0, last_frame = 0;

    out = fopen("vidaa-test.log", "w");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK) != 0) {
        say("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    say("video driver: %s; audio driver: %s", SDL_GetCurrentVideoDriver(), SDL_GetCurrentAudioDriver());

    win = SDL_CreateWindow("vidaa test", 0, 0, 1280, 720, SDL_WINDOW_FULLSCREEN_DESKTOP);
    if (!win) { say("no window: %s", SDL_GetError()); SDL_Quit(); return 1; }
    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) { say("no renderer: %s", SDL_GetError()); SDL_Quit(); return 1; }
    SDL_GetRendererInfo(ren, &info);
    SDL_GetRendererOutputSize(ren, &w, &h);
    say("renderer: %s, output %dx%d, vsync flag %s", info.name, w, h, (info.flags & SDL_RENDERER_PRESENTVSYNC) ? "on" : "off");

    SDL_zero(want);
    want.freq = sound_rate; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 1024; want.callback = on_sound;
    dev = SDL_OpenAudioDevice(NULL, 0, &want, &got, 0);
    if (dev) { sound_rate = got.freq; say("sound: %d Hz, %d channels, %d samples a piece", got.freq, got.channels, got.samples); SDL_PauseAudioDevice(dev, 0); }
    else say("no sound: %s", SDL_GetError());

    say("joysticks found: %d", SDL_NumJoysticks());
    for (i = 0; i < SDL_NumJoysticks(); i++) {
        char guid[40];
        SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i), guid, sizeof(guid));
        say("  %d: \"%s\", guid %s, %s", i, SDL_JoystickNameForIndex(i), guid,
            SDL_IsGameController(i) ? "SDL has a game-controller layout for it" : "no game-controller layout: raw buttons");
    }
    if (SDL_NumJoysticks() > 0) {
        if (SDL_IsGameController(0)) pad = SDL_GameControllerOpen(0);
        else joy = SDL_JoystickOpen(0);
        if (pad) joy = SDL_GameControllerGetJoystick(pad);
        if (joy) say("opened: %d buttons, %d axes, %d hats", SDL_JoystickNumButtons(joy), SDL_JoystickNumAxes(joy), SDL_JoystickNumHats(joy));
    }

    freq = SDL_GetPerformanceFrequency();
    start = mark = SDL_GetPerformanceCounter();
    while (running) {
        SDL_Event e;
        Uint64 now = SDL_GetPerformanceCounter();
        double t = (double)(now - start) / (double)freq, gap = t - last_frame;
        int size = h / 14, left = w / 10, top = h / 2, up = 0, down = 0, lf = 0, rt = 0;
        SDL_Rect bar;

        if (frames && gap > longest) longest = gap;
        last_frame = t;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_QUIT: say("quit asked"); running = 0; break;
            case SDL_KEYDOWN:
                if (!e.key.repeat) say("key down: %s", SDL_GetScancodeName(e.key.keysym.scancode));
                if (e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) running = 0;
                break;
            case SDL_KEYUP: say("key up: %s", SDL_GetScancodeName(e.key.keysym.scancode)); break;
            case SDL_CONTROLLERBUTTONDOWN: say("controller button down: %s", SDL_GameControllerGetStringForButton((SDL_GameControllerButton)e.cbutton.button)); break;
            case SDL_CONTROLLERBUTTONUP: say("controller button up: %s", SDL_GameControllerGetStringForButton((SDL_GameControllerButton)e.cbutton.button)); break;
            case SDL_CONTROLLERAXISMOTION:
                if (e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || e.caxis.axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)
                    say("controller trigger %s: %d", SDL_GameControllerGetStringForAxis((SDL_GameControllerAxis)e.caxis.axis), e.caxis.value);
                break;
            case SDL_JOYBUTTONDOWN: if (!pad) say("joystick button down: %d", e.jbutton.button); break;
            case SDL_JOYBUTTONUP: if (!pad) say("joystick button up: %d", e.jbutton.button); break;
            case SDL_JOYHATMOTION: if (!pad) say("joystick hat %d: %d", e.jhat.hat, e.jhat.value); break;
            case SDL_JOYDEVICEADDED: say("joystick added: device %d", e.jdevice.which); break;
            case SDL_JOYDEVICEREMOVED: say("joystick removed"); break;
            default: break;
            }
        }
        if (t >= seconds) running = 0;

        SDL_SetRenderDrawColor(ren, 12, 16, 36, 255);
        SDL_RenderClear(ren);
        bar.w = w / 60; bar.h = h / 6; bar.y = h / 8;                 /* the sweeping bar */
        bar.x = (int)((t - floor(t)) * (w - bar.w));
        SDL_SetRenderDrawColor(ren, 240, 240, 240, 255);
        SDL_RenderFillRect(ren, &bar);
        for (i = 0; i < 15; i++) {
            int lit = pad ? SDL_GameControllerGetButton(pad, (SDL_GameControllerButton)i)
                          : (joy && i < SDL_JoystickNumButtons(joy) ? SDL_JoystickGetButton(joy, i) : 0);
            square(ren, left + i * (size + size / 4), top, size, lit);
        }
        if (pad) {                                                    /* the two triggers, one row down */
            square(ren, left, top + size + size / 2, size, SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000);
            square(ren, left + size + size / 4, top + size + size / 2, size, SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000);
        }
        if (pad) {
            up =SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP); down = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN);
            lf = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT); rt = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT);
            if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX) < -16000) lf = 1;
            if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX) > 16000) rt = 1;
            if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY) < -16000) up = 1;
            if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY) > 16000) down = 1;
        } else if (joy) {
            Uint8 hat = SDL_JoystickNumHats(joy) ? SDL_JoystickGetHat(joy, 0) : 0;
            up = hat & SDL_HAT_UP; down = hat & SDL_HAT_DOWN; lf = hat & SDL_HAT_LEFT; rt = hat & SDL_HAT_RIGHT;
            if (SDL_JoystickNumAxes(joy) >= 2) {
                if (SDL_JoystickGetAxis(joy, 0) < -16000) lf = 1;
                if (SDL_JoystickGetAxis(joy, 0) > 16000) rt = 1;
                if (SDL_JoystickGetAxis(joy, 1) < -16000) up = 1;
                if (SDL_JoystickGetAxis(joy, 1) > 16000) down = 1;
            }
        }
        square(ren, left + size + size / 4, top - 3 * size, size, up);
        square(ren, left + size + size / 4, top - size - size / 2 + size / 4, size, down);
        square(ren, left, top - 2 * size - size / 8, size, lf);
        square(ren, left + 2 * (size + size / 4), top - 2 * size - size / 8, size, rt);
        SDL_RenderPresent(ren);

        frames++;
        in_second++;
        if ((double)(SDL_GetPerformanceCounter() - mark) / (double)freq >= 5.0) {
            say("%.1f s: %.1f frames a second over the last 5 s", t, in_second / ((double)(SDL_GetPerformanceCounter() - mark) / (double)freq));
            mark = SDL_GetPerformanceCounter();
            in_second = 0;
        }
    }
    {
        double total = (double)(SDL_GetPerformanceCounter() - start) / (double)freq;
        say("ran %.1f s, %d frames, %.1f a second on average; longest wait between frames %.0f ms", total, frames, frames / total, longest * 1000);
    }
    if (pad) SDL_GameControllerClose(pad);
    else if (joy) SDL_JoystickClose(joy);
    if (dev) SDL_CloseAudioDevice(dev);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    say("finished cleanly");
    if (out) fclose(out);
    return 0;
}
