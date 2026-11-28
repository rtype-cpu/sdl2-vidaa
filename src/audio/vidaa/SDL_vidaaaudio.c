/* SDL2 audio driver for Hisense VIDAA televisions ("vidaa").
 *
 * Sound goes to ALSA. libasound.so.2 is loaded at run time, so no ALSA headers are needed to build.
 * The TV's shared output "tvavs" is opened (then "plug:sharespeakout"), 16-bit stereo, about 70 ms of
 * buffer, blocking writes.
 *
 * This file is offered under the same zlib licence as SDL.
 */
#include "../../SDL_internal.h"

#ifdef SDL_AUDIO_DRIVER_VIDAA

#include <dlfcn.h>
#include <stdio.h>

#include "SDL_timer.h"
#include "SDL_audio.h"
#include "../SDL_audio_c.h"
#include "../SDL_sysaudio.h"

#define _THIS SDL_AudioDevice *_this

static struct {
    void *lib, *pcm;
    int (*open)(void **, const char *, int, int);
    int (*set_params)(void *, int, int, unsigned, unsigned, int, unsigned);
    long (*writei)(void *, const void *, unsigned long);
    int (*recover)(void *, int, int);
    int (*drop)(void *);
    int (*close)(void *);
    Uint8 *mix;
    unsigned long gaps;
} tv;

static int VIDAAAUDIO_OpenDevice(_THIS, const char *devname)
{
    static const char *names[] = { "tvavs", "plug:sharespeakout" };
    unsigned i;
    int r = -1;
    (void)devname;
    if (!tv.lib) {
        tv.lib = dlopen("libasound.so.2", RTLD_NOW);
        if (!tv.lib)
            return SDL_SetError("libasound.so.2: %s", dlerror());
        *(void **)&tv.open = dlsym(tv.lib, "snd_pcm_open");
        *(void **)&tv.set_params = dlsym(tv.lib, "snd_pcm_set_params");
        *(void **)&tv.writei = dlsym(tv.lib, "snd_pcm_writei");
        *(void **)&tv.recover = dlsym(tv.lib, "snd_pcm_recover");
        *(void **)&tv.drop = dlsym(tv.lib, "snd_pcm_drop");
        *(void **)&tv.close = dlsym(tv.lib, "snd_pcm_close");
    }
    if (!tv.open || !tv.set_params || !tv.writei || !tv.recover || !tv.close)
        return SDL_SetError("ALSA functions missing");
    _this->spec.format = AUDIO_S16LSB;
    _this->spec.channels = 2;
    if (_this->spec.freq < 8000 || _this->spec.freq > 48000)
        _this->spec.freq = 44100;
    for (i = 0; i < 2 && !tv.pcm; i++) {
        void *pcm = NULL;
        r = tv.open(&pcm, names[i], 0 /* playback */, 0 /* blocking */);
        if (r < 0)
            continue;
        /* signed 16 bit little endian (2), interleaved (3), stereo, resampled by ALSA, about 70 ms */
        r = tv.set_params(pcm, 2, 3, 2, (unsigned)_this->spec.freq, 1, 70000);
        if (r < 0) { tv.close(pcm); continue; }
        tv.pcm = pcm;
        fprintf(stderr, "sdl-vidaa: sound: using %s at %d Hz, %d samples a piece\n", names[i], _this->spec.freq, _this->spec.samples);
    }
    if (!tv.pcm)
        return SDL_SetError("no ALSA output could be opened (%d)", r);
    SDL_CalculateAudioSpec(&_this->spec);
    tv.mix = (Uint8 *)SDL_malloc(_this->spec.size);
    if (!tv.mix)
        return SDL_OutOfMemory();
    SDL_memset(tv.mix, _this->spec.silence, _this->spec.size);
    _this->hidden = (void *)&tv;
    return 0;
}

static void VIDAAAUDIO_PlayDevice(_THIS)
{
    const Uint8 *data = tv.mix;
    unsigned long frames = _this->spec.samples;
    int failures = 0;
    while (tv.pcm && frames) {
        long n = tv.writei(tv.pcm, data, frames);
        if (n < 0) {
            tv.gaps++;
            if (tv.recover(tv.pcm, (int)n, 1) < 0 && ++failures > 20) {
                SDL_OpenedAudioDeviceDisconnected(_this);
                return;
            }
            continue;
        }
        data += n * 4;
        frames -= (unsigned long)n;
    }
}

static Uint8 *VIDAAAUDIO_GetDeviceBuf(_THIS) { return tv.mix; }

static void VIDAAAUDIO_CloseDevice(_THIS)
{
    if (tv.pcm) {
        if (tv.drop) tv.drop(tv.pcm);
        tv.close(tv.pcm);
        tv.pcm = NULL;
    }
    fprintf(stderr, "sdl-vidaa: sound closed, gaps %lu\n", tv.gaps);
    SDL_free(tv.mix);
    tv.mix = NULL;
}

static SDL_bool VIDAAAUDIO_Init(SDL_AudioDriverImpl *impl)
{
    impl->OpenDevice = VIDAAAUDIO_OpenDevice;
    impl->PlayDevice = VIDAAAUDIO_PlayDevice;
    impl->GetDeviceBuf = VIDAAAUDIO_GetDeviceBuf;
    impl->CloseDevice = VIDAAAUDIO_CloseDevice;
    impl->OnlyHasDefaultOutputDevice = SDL_TRUE;
    return SDL_TRUE;
}

AudioBootStrap VIDAAAUDIO_bootstrap = {
    "vidaa", "Hisense VIDAA TV (ALSA loaded at run time)", VIDAAAUDIO_Init, SDL_FALSE
};

#endif
