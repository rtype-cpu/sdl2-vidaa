/* SDL2 video driver for Hisense VIDAA televisions ("vidaa").
 *
 *  - Screen: DirectFB layer 1 under administrative control, switched to 3840x2160 (or left at
 *    1920x1080 with SDL_VIDAA_MODE=1080), and the GPU draws straight into the layer's own surface
 *    through EGL from libmali.so. One full-screen window, OpenGL ES 2 or 3. The layer is put back when
 *    the video subsystem shuts down, at exit(), and on a crash signal.
 *  - Remote control: the TV's remote, over Bluetooth or infrared, is taken for the program while it
 *    runs and arrives as keyboard keys (arrows, Return, Escape; the Home key asks the program to
 *    quit). Pressing Back five times quickly (or holding it for 3 seconds, on remotes that report a
 *    hold) always ends the program, even one that has stopped answering.
 *  - Game controllers are SDL joysticks and game controllers as usual (SDL's Linux joystick code). With
 *    SDL_VIDAA_PAD_KEYS=1 a pad is read here instead and sent as keyboard keys, for programs that are
 *    only set up for a keyboard; Mode + Start then asks the program to quit.
 *  - Presenting does not wait for the screen on this TV, so with a swap interval of 1 the driver paces
 *    frames itself to 60 a second (the rate the TV refreshes its graphics layer at).
 *  - SDL_VIDAA_STATS=1 prints the frame rate and the longest wait between frames every 300 frames.
 *
 * Worked out on one TV (100U7 series, MediaTek, Mali-G57). Never call DirectFB's TestConfiguration,
 * take the layer exclusively at 3840x2160, ask for a buffer mode, or lock the layer's surface to write
 * pixels into it from the processor: each froze the picture or panicked the kernel on the test TV.
 * (Drawing without the GPU goes through a DirectFB window instead: see further down.)
 *
 * This file is offered under the same zlib licence as SDL.
 */
#include "../../SDL_internal.h"

#ifdef SDL_VIDEO_DRIVER_VIDAA

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/input.h>
#include <pthread.h>
#include <poll.h>
#include <directfb.h>

#include "SDL_video.h"
#include "SDL_timer.h"
#include "../SDL_sysvideo.h"
#include "../../events/SDL_events_c.h"
#include "../../events/SDL_keyboard_c.h"

static int pad_keys, stats_on;                /* SDL_VIDAA_PAD_KEYS, SDL_VIDAA_STATS */
static int grab_remote = 1;                   /* SDL_VIDAA_GRAB_REMOTE, off under alvidaa Lane 4 */

#define SAY(...) do { fprintf(stderr, "sdl-vidaa: " __VA_ARGS__); fputc('\n', stderr); } while (0)

/* ---------- EGL, by hand: the TV has no EGL headers or import library ---------- */
#define E_SURFACE_TYPE 0x3033
#define E_WINDOW_BIT 0x0004
#define E_RENDERABLE_TYPE 0x3040
#define E_ES2_BIT 0x0004
#define E_ES3_BIT 0x0040
#define E_RED_SIZE 0x3024
#define E_GREEN_SIZE 0x3023
#define E_BLUE_SIZE 0x3022
#define E_ALPHA_SIZE 0x3021
#define E_DEPTH_SIZE 0x3025
#define E_STENCIL_SIZE 0x3026
#define E_NONE 0x3038
#define E_CONTEXT_CLIENT_VERSION 0x3098
#define E_OPENGL_ES_API 0x30A0

static struct {
    void *lib;
    void *(*GetDisplay)(void *);
    unsigned (*Initialize)(void *, int *, int *);
    unsigned (*BindAPI)(unsigned);
    unsigned (*ChooseConfig)(void *, const int *, void **, int, int *);
    void *(*CreateWindowSurface)(void *, void *, void *, const int *);
    void *(*CreateContext)(void *, void *, void *, const int *);
    unsigned (*MakeCurrent)(void *, void *, void *, void *);
    unsigned (*SwapBuffers)(void *, void *);
    unsigned (*SwapInterval)(void *, int);
    int (*GetError)(void);
    unsigned (*DestroyContext)(void *, void *);
    unsigned (*DestroySurface)(void *, void *);
    unsigned (*Terminate)(void *);
    void *(*GetProcAddress)(const char *);
    void *display, *surface, *context;
    int interval;
} egl;

/* ---------- the screen ---------- */
static struct {
    IDirectFB *dfb;
    IDirectFBDisplayLayer *layer;
    IDirectFBSurface *surface;
    int admin, changed, w, h, started;
} scr;

/* drawing without the GPU (see further down): a DirectFB window of our own */
static struct {
    IDirectFBWindow *window;
    IDirectFBSurface *surface;
    Uint32 *pixels;
    unsigned *forced, original;                   /* the vendor's surface word we changed, and what it held */
    int swap, shown, hidden, refused, frames;
} soft;

static void soft_close(void)
{
    if (soft.window && soft.shown) soft.window->SetOpacity(soft.window, 0);
    if (soft.forced) { *soft.forced = soft.original; soft.forced = NULL; }
    if (soft.surface) { soft.surface->Release(soft.surface); soft.surface = NULL; }
    if (soft.window) { soft.window->Destroy(soft.window); soft.window->Release(soft.window); soft.window = NULL; }
    if (soft.frames) SAY("drawing without the GPU: %d frames shown, %d refused", soft.frames, soft.refused);
    soft.shown = 0;
}

/* The picture is drawn straight into the layer's surface, so the last frame would stay on the TV's
 * screen after the program has gone. Leave an empty, see-through picture instead. Called while the GPU
 * context still exists. */
static void blank_picture(void)
{
    if (egl.display) {
        if (egl.context && egl.surface && egl.lib && egl.MakeCurrent(egl.display, egl.surface, egl.surface, egl.context)) {
            void (*BindFramebuffer)(unsigned, unsigned), (*ColorMask)(unsigned char, unsigned char, unsigned char, unsigned char);
            void (*ClearColor)(float, float, float, float), (*Clear)(unsigned), (*Disable)(unsigned);
            *(void **)&BindFramebuffer = dlsym(egl.lib, "glBindFramebuffer");
            *(void **)&ColorMask = dlsym(egl.lib, "glColorMask");
            *(void **)&ClearColor = dlsym(egl.lib, "glClearColor");
            *(void **)&Clear = dlsym(egl.lib, "glClear");
            *(void **)&Disable = dlsym(egl.lib, "glDisable");
            if (BindFramebuffer && ColorMask && ClearColor && Clear && Disable) {
                BindFramebuffer(0x8D40 /* GL_FRAMEBUFFER */, 0);
                Disable(0x0C11 /* GL_SCISSOR_TEST */);
                ColorMask(1, 1, 1, 1);
                ClearColor(0, 0, 0, 0);
                Clear(0x4000 /* GL_COLOR_BUFFER_BIT */);
                egl.SwapBuffers(egl.display, egl.surface);
            }
        }
    }
}

static volatile int forced_exit;              /* the watcher is ending a program that stopped answering */

static void screen_restore(void)
{
    static union { DFBDisplayLayerConfig c; char room[1024]; } back;
    if (!scr.started)
        return;
    scr.started = 0;
    if (egl.display && !forced_exit) {
        blank_picture();
        egl.MakeCurrent(egl.display, NULL, NULL, NULL);
        if (egl.context) egl.DestroyContext(egl.display, egl.context);
        if (egl.surface) egl.DestroySurface(egl.display, egl.surface);
        egl.Terminate(egl.display);
        egl.display = egl.surface = egl.context = NULL;
    }
    soft_close();
    if (scr.surface) { scr.surface->Release(scr.surface); scr.surface = NULL; }
    if (scr.layer && scr.changed) {
        memset(&back, 0, sizeof(back));
        back.c.flags = DLCONF_WIDTH | DLCONF_HEIGHT;
        back.c.width = 1920;
        back.c.height = 1080;
        SAY("layer put back to 1920x1080: result %d", (int)scr.layer->SetConfiguration(scr.layer, &back.c));
        scr.changed = 0;
    } else if (scr.layer && scr.admin) {
        /* The layer was left at its own size, and our picture has just been emptied. Nothing tells the
         * TV's interface to draw itself again, so a program started over SSH left a black screen until
         * Home was pressed. Setting the layer's size again makes the TV redraw. */
        const char *how = getenv("SDL_VIDAA_REDRAW");               /* 0 = do nothing, 2 = by way of 3840x2160 */
        int mode = how ? atoi(how) : 1;
        memset(&back, 0, sizeof(back));
        back.c.flags = DLCONF_WIDTH | DLCONF_HEIGHT;
        if (mode == 2) {
            back.c.width = 3840;
            back.c.height = 2160;
            scr.layer->SetConfiguration(scr.layer, &back.c);
        }
        back.c.width = scr.w;
        back.c.height = scr.h;
        if (mode) SAY("layer size set again so that the TV redraws: result %d", (int)scr.layer->SetConfiguration(scr.layer, &back.c));
    }
    if (scr.layer && scr.admin) { scr.layer->SetCooperativeLevel(scr.layer, DLSCL_SHARED); scr.admin = 0; }
    if (scr.layer) { scr.layer->Release(scr.layer); scr.layer = NULL; }
    if (scr.dfb) { scr.dfb->Release(scr.dfb); scr.dfb = NULL; }
}

static void on_crash(int sig)
{
    signal(sig, SIG_DFL);
    SAY("signal %d: putting the screen back", sig);
    screen_restore();
    raise(sig);
}

static int screen_start(void)
{
    static union { DFBDisplayLayerConfig c; char room[1024]; } now_box, ask, got;
    DFBResult (*init)(int *, char **[]);
    DFBResult (*create)(IDirectFB **);
    DFBResult r;
    void *lib;
    const char *mode = getenv("SDL_VIDAA_MODE");
    int want_4k = !(mode && !strncmp(mode, "1080", 4));

    if (scr.started)
        return 1;
    lib = dlopen("libdirectfb-1.4.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) { SAY("cannot load the graphics library: %s", dlerror()); return 0; }
    init = (DFBResult (*)(int *, char **[]))dlsym(lib, "DirectFBInit");
    create = (DFBResult (*)(IDirectFB **))dlsym(lib, "DirectFBCreate");
    if (!init || !create) { SAY("DirectFB functions missing"); return 0; }
    if (init(NULL, NULL) != DFB_OK || create(&scr.dfb) != DFB_OK || !scr.dfb) { SAY("DirectFB did not start"); return 0; }
    scr.started = 1;
    atexit(screen_restore);
    signal(SIGSEGV, on_crash); signal(SIGBUS, on_crash); signal(SIGABRT, on_crash);
    signal(SIGFPE, on_crash); signal(SIGILL, on_crash);
    if (scr.dfb->GetDisplayLayer(scr.dfb, 1, &scr.layer) != DFB_OK) { SAY("no layer 1"); goto fail; }
    memset(&now_box, 0, sizeof(now_box));
    scr.layer->GetConfiguration(scr.layer, &now_box.c);
    r = scr.layer->SetCooperativeLevel(scr.layer, DLSCL_ADMINISTRATIVE);
    if (r != DFB_OK) { SAY("layer control refused (%d)", (int)r); goto fail; }
    scr.admin = 1;
    scr.w = now_box.c.width;
    scr.h = now_box.c.height;
    if (want_4k && now_box.c.width == 1920 && now_box.c.height == 1080) {
        memset(&ask, 0, sizeof(ask));
        ask.c.flags = DLCONF_WIDTH | DLCONF_HEIGHT;
        ask.c.width = 3840;
        ask.c.height = 2160;
        r = scr.layer->SetConfiguration(scr.layer, &ask.c);
        scr.changed = 1;
        memset(&got, 0, sizeof(got));
        scr.layer->GetConfiguration(scr.layer, &got.c);
        if (r != DFB_OK || got.c.width != 3840 || got.c.height != 2160) { SAY("4K layer refused (%d)", (int)r); goto fail; }
        scr.w = 3840;
        scr.h = 2160;
    }
    if (scr.layer->GetSurface(scr.layer, &scr.surface) != DFB_OK || !scr.surface) { SAY("no layer surface"); goto fail; }
    SAY("screen: layer is %dx%d", scr.w, scr.h);
    return 1;
fail:
    screen_restore();
    return 0;
}

/* ---------- OpenGL ES through EGL ---------- */
static int VIDAA_GL_LoadLibrary(_THIS, const char *path)
{
    (void)path;
    if (egl.lib)
        return 0;
    {
        const char *off = getenv("SDL_VIDAA_NO_GPU");     /* a test switch: behave like a TV whose GPU cannot be used */
        if (off && *off && *off != '0')
            return SDL_SetError("the GPU is switched off for a test (SDL_VIDAA_NO_GPU)");
    }
    egl.lib = dlopen("libmali.so", RTLD_NOW | RTLD_GLOBAL);
    if (!egl.lib)
        return SDL_SetError("libmali.so: %s", dlerror());
#define EL(n) *(void **)&egl.n = dlsym(egl.lib, "egl" #n); if (!egl.n) return SDL_SetError("egl" #n " missing")
    EL(GetDisplay); EL(Initialize); EL(BindAPI); EL(ChooseConfig); EL(CreateWindowSurface); EL(CreateContext);
    EL(MakeCurrent); EL(SwapBuffers); EL(SwapInterval); EL(GetError); EL(DestroyContext); EL(DestroySurface);
    EL(Terminate); EL(GetProcAddress);
#undef EL
    return 0;
}

static void *VIDAA_GL_GetProcAddress(_THIS, const char *proc)
{
    void *f = egl.lib ? dlsym(egl.lib, proc) : NULL;
    if (!f && egl.GetProcAddress)
        f = egl.GetProcAddress(proc);
    return f;
}

static void VIDAA_GL_UnloadLibrary(_THIS) {}

static SDL_GLContext VIDAA_GL_CreateContext(_THIS, SDL_Window *window)
{
    int want[32], n = 0, count = 0, i, version[3];
    void *configs[32];
    int major = _this->gl_config.major_version >= 2 ? _this->gl_config.major_version : 2;

    if (egl.context) { SDL_SetError("only one GPU context"); return NULL; }
    if (!scr.surface) { SDL_SetError("no screen"); return NULL; }
    want[n++] = E_SURFACE_TYPE; want[n++] = E_WINDOW_BIT;
    want[n++] = E_RENDERABLE_TYPE; want[n++] = major >= 3 ? E_ES3_BIT : E_ES2_BIT;
    want[n++] = E_RED_SIZE; want[n++] = 8;
    want[n++] = E_GREEN_SIZE; want[n++] = 8;
    want[n++] = E_BLUE_SIZE; want[n++] = 8;
    if (_this->gl_config.depth_size) { want[n++] = E_DEPTH_SIZE; want[n++] = _this->gl_config.depth_size; }
    if (_this->gl_config.stencil_size) { want[n++] = E_STENCIL_SIZE; want[n++] = _this->gl_config.stencil_size; }
    want[n++] = E_NONE;
    version[0] = E_CONTEXT_CLIENT_VERSION; version[1] = major; version[2] = E_NONE;

    egl.display = egl.GetDisplay(NULL);
    if (!egl.display || !egl.Initialize(egl.display, NULL, NULL)) {
        SDL_SetError("no EGL display (0x%x)", egl.GetError());
        egl.display = NULL;
        return NULL;
    }
    egl.BindAPI(E_OPENGL_ES_API);
    if (!egl.ChooseConfig(egl.display, want, configs, 32, &count) || count < 1) {
        SDL_SetError("no GPU config for ES %d, depth %d, stencil %d", major, _this->gl_config.depth_size, _this->gl_config.stencil_size);
        return NULL;
    }
    for (i = 0; i < count && !egl.surface; i++) {
        egl.surface = egl.CreateWindowSurface(egl.display, configs[i], scr.surface, NULL);
        if (egl.surface)
            egl.context = egl.CreateContext(egl.display, configs[i], NULL, version);
    }
    if (!egl.surface || !egl.context || !egl.MakeCurrent(egl.display, egl.surface, egl.surface, egl.context)) {
        SDL_SetError("GPU surface or context refused (0x%x)", egl.GetError());
        return NULL;
    }
    SAY("GPU: OpenGL ES %d context, %d config(s) offered, depth %d, stencil %d", major, count,
        _this->gl_config.depth_size, _this->gl_config.stencil_size);
    return (SDL_GLContext)egl.context;
}

static int VIDAA_GL_MakeCurrent(_THIS, SDL_Window *window, SDL_GLContext context)
{
    if (!egl.display)
        return 0;
    if (!context || !window)
        return egl.MakeCurrent(egl.display, NULL, NULL, NULL) ? 0 : SDL_SetError("release failed");
    return egl.MakeCurrent(egl.display, egl.surface, egl.surface, egl.context) ? 0 : SDL_SetError("make current failed (0x%x)", egl.GetError());
}

static int VIDAA_GL_SetSwapInterval(_THIS, int interval)
{
    if (!egl.display)
        return SDL_SetError("no display");
    egl.SwapInterval(egl.display, interval < 0 ? 1 : interval);
    egl.interval = interval;
    return 0;
}

static int VIDAA_GL_GetSwapInterval(_THIS) { return egl.interval; }

/* The TV mixes its graphics layer over the video plane using the layer's alpha. Programs written for a
 * desktop leave whatever alpha their drawing produced in the picture (GZDoom's sky has alpha 0), and
 * those parts would show black. So, just before presenting, alpha is set to 1 over the whole picture;
 * the GL state touched is put back. SDL_VIDAA_KEEP_ALPHA=1 turns this off. */
static void make_opaque(void)
{
    static int state;                             /* 0 not set up, 1 ready, -1 off */
    static void (*GetIntegerv)(unsigned, int *), (*GetBooleanv)(unsigned, unsigned char *), (*GetFloatv)(unsigned, float *);
    static unsigned char (*IsEnabled)(unsigned);
    static void (*BindFramebuffer)(unsigned, unsigned), (*ColorMask)(unsigned char, unsigned char, unsigned char, unsigned char);
    static void (*ClearColor)(float, float, float, float), (*Clear)(unsigned), (*Enable)(unsigned), (*Disable)(unsigned);
    int fbo = 0;
    unsigned char mask[4] = { 1, 1, 1, 1 }, scissor;
    float colour[4] = { 0, 0, 0, 0 };

    if (state == 0) {
        const char *e = getenv("SDL_VIDAA_KEEP_ALPHA");
        state = -1;
        if (!(e && *e && *e != '0') && egl.lib) {
            *(void **)&GetIntegerv = dlsym(egl.lib, "glGetIntegerv");
            *(void **)&GetBooleanv = dlsym(egl.lib, "glGetBooleanv");
            *(void **)&GetFloatv = dlsym(egl.lib, "glGetFloatv");
            *(void **)&IsEnabled = dlsym(egl.lib, "glIsEnabled");
            *(void **)&BindFramebuffer = dlsym(egl.lib, "glBindFramebuffer");
            *(void **)&ColorMask = dlsym(egl.lib, "glColorMask");
            *(void **)&ClearColor = dlsym(egl.lib, "glClearColor");
            *(void **)&Clear = dlsym(egl.lib, "glClear");
            *(void **)&Enable = dlsym(egl.lib, "glEnable");
            *(void **)&Disable = dlsym(egl.lib, "glDisable");
            if (GetIntegerv && GetBooleanv && GetFloatv && IsEnabled && BindFramebuffer && ColorMask && ClearColor && Clear && Enable && Disable)
                state = 1;
        }
    }
    if (state != 1)
        return;
    GetIntegerv(0x8CA6 /* GL_FRAMEBUFFER_BINDING */, &fbo);
    GetBooleanv(0x0C23 /* GL_COLOR_WRITEMASK */, mask);
    GetFloatv(0x0C22 /* GL_COLOR_CLEAR_VALUE */, colour);
    scissor = IsEnabled(0x0C11 /* GL_SCISSOR_TEST */);
    if (fbo) BindFramebuffer(0x8D40 /* GL_FRAMEBUFFER */, 0);
    if (scissor) Disable(0x0C11);
    ColorMask(0, 0, 0, 1);
    ClearColor(0, 0, 0, 1);
    Clear(0x4000 /* GL_COLOR_BUFFER_BIT */);
    ClearColor(colour[0], colour[1], colour[2], colour[3]);
    ColorMask(mask[0], mask[1], mask[2], mask[3]);
    if (scissor) Enable(0x0C11);
    if (fbo) BindFramebuffer(0x8D40, (unsigned)fbo);
}

static int VIDAA_GL_SwapWindow(_THIS, SDL_Window *window)
{
    static Uint64 mark, in_swap, last, longest;
    static int stalls;
    static int frames;
    Uint64 t0, t1;
    unsigned ok;
    if (!egl.display || !egl.surface)
        return SDL_SetError("no surface");
    t0 = SDL_GetPerformanceCounter();
    make_opaque();
    ok = egl.SwapBuffers(egl.display, egl.surface);
    if (egl.interval != 0) {
        /* Presenting returns at once on this TV, so vertical sync is done by the clock: no more than
         * one frame every 1/60 s. It is not locked to the screen's own timing. */
        static Uint64 due;
        const Uint64 f = SDL_GetPerformanceFrequency(), step = f / 60;
        Uint64 t = SDL_GetPerformanceCounter();
        if (due == 0 || t > due + step)
            due = t;                              /* the first frame, or we fell behind: start again from now */
        else if (t < due)
            usleep((useconds_t)((due - t) * 1000000 / f));
        due += step;
    }
    t1 = SDL_GetPerformanceCounter();
    /* every 300 frames: how fast the program is presenting, and how long presenting itself takes */
    if (!mark) mark = t0;
    if (last) {
        Uint64 gap = t0 - last;                                /* from one frame handed over to the next */
        if (gap > longest) longest = gap;
        if (gap * 20 > SDL_GetPerformanceFrequency()) stalls++;  /* over 50 ms */
    }
    last = t0;
    in_swap += t1 - t0;
    if (++frames == 300 && !stats_on) { frames = 0; in_swap = 0; mark = t1; longest = 0; stalls = 0; }
    if (frames == 300) {
        double f = (double)SDL_GetPerformanceFrequency();
        SAY("%.1f frames a second; presenting takes %.1f ms a frame; longest wait between frames %.0f ms, %d over 50 ms",
            frames * f / (double)(t1 - mark), in_swap * 1000.0 / f / frames, longest * 1000.0 / f, stalls);
        frames = 0; in_swap = 0; mark = t1; longest = 0; stalls = 0;
    }
    return ok ? 0 : SDL_SetError("swap failed (0x%x)", egl.GetError());
}

static void VIDAA_GL_DeleteContext(_THIS, SDL_GLContext context)
{
    if (egl.display && egl.context) {
        blank_picture();
        egl.MakeCurrent(egl.display, NULL, NULL, NULL);
        egl.DestroyContext(egl.display, egl.context);
        egl.context = NULL;
        if (egl.surface) { egl.DestroySurface(egl.display, egl.surface); egl.surface = NULL; }
    }
}

/* ---------- controls: the remote (and, if asked, a gamepad) as keyboard keys ---------- */
#define MAX_IN 8
static struct { int fd, number, pad, grabbed, dead, layout, mid_x, mid_y, half_x, half_y; } in[MAX_IN];
static int inputs, mode_down, pump_count;
static int held_dir[4];                      /* left, right, up, down as last sent */
static struct { int skip; ino_t ino; time_t made; } seen[32];   /* devices already looked at and left alone */

static pthread_mutex_t in_lock = PTHREAD_MUTEX_INITIALIZER;     /* the list of devices: main thread and the watcher */
static volatile int watcher_stop;

static int has_bit(const unsigned long *bits, int n) { return (bits[n / (8 * sizeof(long))] >> (n % (8 * sizeof(long)))) & 1; }

/* A saved controller layout (/APPS/vidaa-retro/pad.txt, made by vidaa-retro's padsetup program). The
 * pad-as-keys table below is written for the 8BitDo M30's codes; for the controller named in that file,
 * what it sends is first turned into those codes. Only used with SDL_VIDAA_PAD_KEYS=1. */
static struct {
    char name[128];
    int loaded, n;
    struct { int is_axis, code, sign, to, down; } e[32];
    int mid[ABS_CNT], half[ABS_CNT];
} layout;

static void layout_load(void)
{
    static const struct { const char *role; int to; } roles[] = {
        { "A", 0x122 }, { "B", 0x121 }, { "C", 0x125 }, { "X", 0x123 }, { "Y", 0x120 }, { "Z", 0x124 },
        { "L", 0x126 }, { "R", 0x127 }, { "MODE", 0x128 }, { "START", 0x129 },
        { "LEFT", -1 }, { "RIGHT", -2 }, { "UP", -3 }, { "DOWN", -4 } };       /* directions: dir(0..3) */
    FILE *f;
    char line[256];
    if (layout.loaded)
        return;
    layout.loaded = 1;
    f = fopen("/APPS/vidaa-retro/pad.txt", "r");
    if (!f)
        return;
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        unsigned i;
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '#' || !eq)
            continue;
        *eq++ = 0;
        if (!strcmp(line, "name")) { snprintf(layout.name, sizeof(layout.name), "%s", eq); continue; }
        for (i = 0; i < sizeof(roles) / sizeof(roles[0]) && layout.n < 32; i++) {
            if (strcmp(line, roles[i].role) || (eq[0] != 'k' && eq[0] != 'a'))
                continue;
            layout.e[layout.n].is_axis = eq[0] == 'a';
            layout.e[layout.n].code = atoi(eq + 1);
            layout.e[layout.n].sign = strchr(eq, '-') ? -1 : 1;
            layout.e[layout.n].to = roles[i].to;
            layout.e[layout.n].down = 0;
            layout.n++;
        }
    }
    fclose(f);
    if (!layout.name[0]) layout.n = 0;
    if (layout.n) SAY("controller layout: %d controls saved for \"%s\"", layout.n, layout.name);
}

static int layout_for(const char *name) { layout_load(); return layout.n > 0 && !strcmp(name, layout.name); }

static void inputs_open(void)
{
    int n, i;
    for (n = 0; n < 32 && inputs < MAX_IN; n++) {
        char path[32], name[128] = "";
        unsigned long keys[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))], axes[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))];
        int fd, pad, remote;
        for (i = 0; i < inputs && in[i].number != n; i++)
            ;
        if (i < inputs)
            continue;
        snprintf(path, sizeof(path), "/dev/input/event%d", n);
        {
            /* Opening and questioning every device takes long enough to stall the picture, so a device
             * that was not wanted is not opened again unless it has been replaced by a new one. */
            struct stat st;
            if (stat(path, &st) != 0)
                continue;
            if (seen[n].skip && seen[n].ino == st.st_ino && seen[n].made == st.st_ctime)
                continue;
            seen[n].skip = 0;
            seen[n].ino = st.st_ino;
            seen[n].made = st.st_ctime;
        }
        fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0)
            continue;
        memset(keys, 0, sizeof(keys));
        memset(axes, 0, sizeof(axes));
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys);
        ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(axes)), axes);
        /* The TV's remote: over Bluetooth it is a device with "Hisense" in its name, over infrared it
         * arrives through the TV's own receiver. Both are taken for this program while it runs, so
         * that the TV's own interface does not also act on every press behind it, unless grab_remote
         * says otherwise (under alvidaa's Lane 4 launcher). */
        remote = strstr(name, "Hisense") != NULL || strstr(name, "IR Receiver") != NULL;
        pad = !remote && (has_bit(keys, BTN_SOUTH) || has_bit(keys, BTN_TRIGGER)) && (has_bit(axes, ABS_X) || has_bit(axes, ABS_HAT0X)) &&
              !strstr(name, "MTK") && !strstr(name, "VOC") && !strstr(name, "uinput");
        if (!remote && layout_for(name)) pad = 1;   /* the controller padsetup was taught */
        if (pad && !pad_keys) pad = 0;            /* the pad belongs to SDL's joystick code */
        if (!pad && !remote) { seen[n].skip = 1; close(fd); continue; }
        memset(&in[inputs], 0, sizeof(in[inputs]));
        in[inputs].fd = fd;
        in[inputs].number = n;
        in[inputs].pad = pad;
        in[inputs].layout = pad && layout_for(name);
        if (in[inputs].layout) {
            int k;
            for (k = 0; k < layout.n; k++) {
                struct input_absinfo a;
                int c = layout.e[k].code;
                if (layout.e[k].is_axis && c >= 0 && c < ABS_CNT && ioctl(fd, EVIOCGABS(c), &a) == 0) {
                    layout.mid[c] = (a.minimum + a.maximum) / 2;
                    layout.half[c] = (a.maximum - a.minimum) / 4;
                }
            }
        }
        if (pad) {
            struct input_absinfo a;
            if (ioctl(fd, EVIOCGABS(ABS_X), &a) == 0) { in[inputs].mid_x = (a.minimum + a.maximum) / 2; in[inputs].half_x = (a.maximum - a.minimum) / 4; }
            if (ioctl(fd, EVIOCGABS(ABS_Y), &a) == 0) { in[inputs].mid_y = (a.minimum + a.maximum) / 2; in[inputs].half_y = (a.maximum - a.minimum) / 4; }
        }
        in[inputs].grabbed = (pad || grab_remote) && ioctl(fd, EVIOCGRAB, 1) == 0;
        SAY("input %d \"%s\": %s%s", n, name, pad ? "gamepad" : "remote",
            in[inputs].grabbed ? ", taken over" : pad || grab_remote ? "" : ", shared with the TV");
        inputs++;
    }
}

static void inputs_close(void)
{
    pthread_mutex_lock(&in_lock);
    while (inputs) {
        inputs--;
        if (in[inputs].grabbed) ioctl(in[inputs].fd, EVIOCGRAB, 0);
        close(in[inputs].fd);
    }
    pthread_mutex_unlock(&in_lock);
}

/* The way out. Taking the remote means the TV no longer reacts to it, so a program that has stopped
 * answering would leave the viewer with a remote that does nothing. This watcher runs beside the
 * program and does not depend on it. It is the one that reads the remote: every key is passed on to
 * the program through a small queue, and when Back (or Exit) is held for 3 seconds it asks the program
 * to quit; if the program is still there 2 seconds later it puts the screen back and ends the program
 * itself. Remotes differ in how a held button arrives: as one press and, much later, one release; or
 * as press after press; and the infrared receiver of the test TV reports a held Back as one short
 * press and nothing more. So "held" here means down, or pressed again within 0.7 seconds of a release,
 * and pressing Back five times within 3 seconds counts the same, for remotes where a hold cannot be seen. */
static struct { unsigned short code; int value, number; } keyq[64];
static int keyq_head, keyq_tail;                  /* guarded by in_lock */

static void *watcher(void *unused)
{
    Uint32 hold_start = 0, last_back = 0, asked_at = 0;
    Uint32 presses[5] = { 0, 0, 0, 0, 0 };          /* when the last five presses of Back came */
    int back_down = 0, press_n = 0;
    (void)unused;
    while (!watcher_stop) {
        struct pollfd fds[MAX_IN];
        int idx[MAX_IN], n = 0, i;
        Uint32 now;
        pthread_mutex_lock(&in_lock);
        for (i = 0; i < inputs; i++)
            if (!in[i].pad && !in[i].dead) { fds[n].fd = in[i].fd; fds[n].events = POLLIN; fds[n].revents = 0; idx[n++] = in[i].number; }
        pthread_mutex_unlock(&in_lock);
        if (n == 0) usleep(250000); else poll(fds, (nfds_t)n, 250);
        now = SDL_GetTicks();
        for (i = 0; i < n; i++) {
            struct input_event e;
            ssize_t got;
            if (!(fds[i].revents & (POLLIN | POLLERR | POLLHUP))) continue;
            while ((got = read(fds[i].fd, &e, sizeof(e))) == (ssize_t)sizeof(e)) {
                if (e.type != EV_KEY) continue;
                /* Volume and mute belong to the TV. The remote is taken over while a program runs, so the TV
                 * never sees them: each press is played to the TV again, as one tap, by letting go of the
                 * remote for a moment and writing the key into it.
                 * The kernel drops a key event that does not change the key's state, and after a real press
                 * the key already counts as down. So a press is written as up, down, up: the TV sees a whole
                 * tap, and the key is left "up", which also lets the remote's repeats (value 2, which the
                 * kernel always passes) each be written as another tap. The real release then changes
                 * nothing and never arrives. What is written comes back to this reader too: it is told
                 * apart by arriving within a moment of being written. */
                if (e.code == KEY_VOLUMEUP || e.code == KEY_VOLUMEDOWN || e.code == KEY_MUTE) {
                    static Uint32 wrote_at;
                    struct input_event out[6];
                    int n = 0, first = e.value == 1;
                    char path[40];
                    int wfd;
                    if (SDL_getenv("SDL_VIDAA_KEEP_VOLUME_KEYS")) goto keep;
                    if (!grab_remote) continue;          /* the remote is shared: the TV has had the key already */
                    if (e.value != 2 && wrote_at && SDL_GetTicks() - wrote_at < 80) continue;   /* our own writing coming back */
                    if (e.value == 0) continue;                                                 /* a release: nothing to play */
                    if (e.value == 2 && e.code == KEY_MUTE) continue;                           /* mute does not repeat */
                    memset(out, 0, sizeof(out));
                    if (first) {
                        out[n].type = EV_KEY; out[n].code = e.code; out[n++].value = 0;
                        out[n].type = EV_SYN; out[n++].code = SYN_REPORT;
                    }
                    out[n].type = EV_KEY; out[n].code = e.code; out[n++].value = 1;
                    out[n].type = EV_SYN; out[n++].code = SYN_REPORT;
                    SDL_snprintf(path, sizeof(path), "/dev/input/event%d", idx[i]);
                    wfd = open(path, O_WRONLY | O_NONBLOCK);
                    if (wfd < 0) {
                        if (stats_on) fprintf(stderr, "sdl-vidaa: volume key %d: could not open %s to play it to the TV (error %d)\n", e.code, path, errno);
                        continue;
                    }
                    ioctl(fds[i].fd, EVIOCGRAB, 0);
                    {
                        ssize_t a = write(wfd, out, (size_t)n * sizeof(out[0])), b;
                        usleep(20000);                   /* a tap the TV can tell is a tap */
                        out[0].type = EV_KEY; out[0].code = e.code; out[0].value = 0;
                        out[1].type = EV_SYN; out[1].code = SYN_REPORT; out[1].value = 0;
                        b = write(wfd, out, 2 * sizeof(out[0]));
                        usleep(15000);                   /* time for the TV to read it before the remote is taken back */
                        if (stats_on) fprintf(stderr, "sdl-vidaa: volume key %d (%s) played to the TV: wrote %d and %d bytes\n", e.code, first ? "press" : "repeat", (int)a, (int)b);
                    }
                    ioctl(fds[i].fd, EVIOCGRAB, 1);
                    close(wfd);
                    wrote_at = SDL_GetTicks();
                    if (!wrote_at) wrote_at = 1;
                    continue;
                }
            keep:
                if (e.code == KEY_BACK || e.code == KEY_EXIT || e.code == KEY_ESC) {
                    if (e.value == 1) {                  /* a fresh press: remember when, for "five presses in 3 seconds" */
                        presses[press_n++ % 5] = now ? now : 1;
                    }
                    if (e.value != 0) {                  /* pressed, or the remote repeating it */
                        if (!back_down && (!last_back || now - last_back > 700)) hold_start = now;
                        back_down = 1;
                    } else back_down = 0;                /* let go: may be pressed again at once by a repeating remote */
                    last_back = now ? now : 1;
                } else if (e.value != 0) { back_down = 0; last_back = 0; memset(presses, 0, sizeof(presses)); }
                pthread_mutex_lock(&in_lock);
                if ((keyq_head + 1) % 64 != keyq_tail) {
                    keyq[keyq_head].code = e.code; keyq[keyq_head].value = e.value; keyq[keyq_head].number = idx[i];
                    keyq_head = (keyq_head + 1) % 64;
                }
                pthread_mutex_unlock(&in_lock);
            }
            if (got < 0 && errno != EAGAIN && errno != EINTR) {     /* the device went away: the main thread tidies up */
                int k;
                pthread_mutex_lock(&in_lock);
                for (k = 0; k < inputs; k++) if (in[k].number == idx[i]) in[k].dead = 1;
                pthread_mutex_unlock(&in_lock);
            }
        }
        if (back_down) last_back = now ? now : 1;         /* still down: nothing arrives while a button is simply held */
        else if (last_back && now - last_back > 700) last_back = 0;
        if (asked_at) {
            if (now - asked_at > 2000) {
                SAY("Back was held and the program did not quit: ending it");
                forced_exit = 1;
                screen_restore();
                _exit(3);
            }
        } else if ((last_back && now - hold_start >= 3000) ||
                   (presses[0] && presses[1] && presses[2] && presses[3] && presses[4] && now - presses[press_n % 5] <= 3000)) {
            SDL_Event e;
            SAY("Back held for 3 seconds, or pressed five times in 3 seconds: quit asked");
            SDL_zero(e);
            e.type = SDL_QUIT;
            SDL_PushEvent(&e);
            asked_at = now ? now : 1;
        }
    }
    return NULL;
}

static void key(SDL_Scancode code, int down) { SDL_SendKeyboardKey(down ? SDL_PRESSED : SDL_RELEASED, code); }

static void dir(int which, int down)
{
    static const SDL_Scancode codes[4] = { SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT, SDL_SCANCODE_UP, SDL_SCANCODE_DOWN };
    if (held_dir[which] != down) { held_dir[which] = down; key(codes[which], down); }
}

/* With SDL_VIDAA_PAD_KEYS=1: the 8BitDo M30 (2.4 GHz receiver) as keys, and always the TV's remote. */
static void key_event(int code, int value)
{
    if (value == 2)
        return;
    switch (code) {
    case 0x122: key(SDL_SCANCODE_RETURN, value); return;      /* A */
    case 0x121: key(SDL_SCANCODE_SPACE, value); return;       /* B */
    case 0x125: key(SDL_SCANCODE_LSHIFT, value); return;      /* C */
    case 0x123: key(SDL_SCANCODE_Q, value); return;           /* X */
    case 0x120: key(SDL_SCANCODE_E, value); return;           /* Y */
    case 0x124: key(SDL_SCANCODE_TAB, value); return;         /* Z */
    case 0x126: key(SDL_SCANCODE_COMMA, value); return;       /* left shoulder */
    case 0x127: key(SDL_SCANCODE_PERIOD, value); return;      /* right shoulder */
    case 0x128: mode_down = value; return;                    /* Mode: shortcut key only */
    case 0x129:                                               /* Start; with Mode held: quit */
        if (value && mode_down) { SAY("Mode + Start: quit asked"); SDL_SendQuit(); return; }
        key(SDL_SCANCODE_ESCAPE, value); return;
    /* the TV's Bluetooth remote */
    case KEY_UP: key(SDL_SCANCODE_UP, value); return;
    case KEY_DOWN: key(SDL_SCANCODE_DOWN, value); return;
    case KEY_LEFT: key(SDL_SCANCODE_LEFT, value); return;
    case KEY_RIGHT: key(SDL_SCANCODE_RIGHT, value); return;
    case KEY_OK: case KEY_ENTER: case KEY_SELECT: case KEY_KPENTER: key(SDL_SCANCODE_RETURN, value); return;
    case KEY_BACK: case KEY_ESC: case KEY_EXIT: key(SDL_SCANCODE_ESCAPE, value); return;
    case KEY_HOMEPAGE: case KEY_HOME: if (value) SDL_SendQuit(); return;
    /* channel and number buttons, for programs that play television */
    case KEY_CHANNELUP: key(SDL_SCANCODE_PAGEUP, value); return;
    case KEY_CHANNELDOWN: key(SDL_SCANCODE_PAGEDOWN, value); return;
    case KEY_0: case KEY_NUMERIC_0: key(SDL_SCANCODE_0, value); return;
    case KEY_INFO: key(SDL_SCANCODE_I, value); return;
    default:
        if (code >= KEY_1 && code <= KEY_9) key((SDL_Scancode)(SDL_SCANCODE_1 + (code - KEY_1)), value);
        else if (code >= KEY_NUMERIC_1 && code <= KEY_NUMERIC_9) key((SDL_Scancode)(SDL_SCANCODE_1 + (code - KEY_NUMERIC_1)), value);
        return;
    }
}

static void VIDAA_PumpEvents(_THIS)
{
    struct input_event e;
    int i;
    {
        static Uint32 looked_at;
        Uint32 t = SDL_GetTicks();
        if (!pump_count++ || t - looked_at >= 2000) { looked_at = t; pthread_mutex_lock(&in_lock); inputs_open(); pthread_mutex_unlock(&in_lock); }
    }
    for (;;) {                                     /* the remote's keys, read by the watcher */
        int code, value, number;
        pthread_mutex_lock(&in_lock);
        if (keyq_tail == keyq_head) { pthread_mutex_unlock(&in_lock); break; }
        code = keyq[keyq_tail].code; value = keyq[keyq_tail].value; number = keyq[keyq_tail].number;
        keyq_tail = (keyq_tail + 1) % 64;
        pthread_mutex_unlock(&in_lock);
        if (stats_on) SAY("%u ms: input %d key code %d (0x%x) %s", (unsigned)SDL_GetTicks(), number, code, code, value == 2 ? "repeat" : value ? "down" : "up");
        key_event(code, value);
    }
    for (i = 0; i < inputs; i++) {
        ssize_t got = 0;
        if (in[i].pad) {
            while ((got = read(in[i].fd, &e, sizeof(e))) == (ssize_t)sizeof(e)) {
                if (in[i].layout) {                 /* a taught controller: turn what it sends into the M30's codes */
                    int k;
                    for (k = 0; k < layout.n; k++) {
                        int down;
                        if (layout.e[k].code != e.code || layout.e[k].is_axis != (e.type == EV_ABS) || (e.type != EV_KEY && e.type != EV_ABS))
                            continue;
                        if (e.type == EV_KEY) { if (e.value == 2) continue; down = e.value != 0; }
                        else down = layout.e[k].sign < 0 ? e.value < layout.mid[e.code] - layout.half[e.code] : e.value > layout.mid[e.code] + layout.half[e.code];
                        if (down == layout.e[k].down)
                            continue;
                        layout.e[k].down = down;
                        if (layout.e[k].to < 0) dir(-layout.e[k].to - 1, down);
                        else key_event(layout.e[k].to, down);
                    }
                }
                else if (e.type == EV_KEY)
                    key_event(e.code, e.value);
                else if (e.type == EV_ABS) {
                    if (e.code == ABS_HAT0X) { dir(0, e.value < 0); dir(1, e.value > 0); }
                    if (e.code == ABS_HAT0Y) { dir(2, e.value < 0); dir(3, e.value > 0); }
                    if (e.code == ABS_X && in[i].half_x) { dir(0, e.value < in[i].mid_x - in[i].half_x); dir(1, e.value > in[i].mid_x + in[i].half_x); }
                    if (e.code == ABS_Y && in[i].half_y) { dir(2, e.value < in[i].mid_y - in[i].half_y); dir(3, e.value > in[i].mid_y + in[i].half_y); }
                }
            }
        }
        if (in[i].dead || (in[i].pad && got < 0 && errno != EAGAIN && errno != EINTR)) {
            SAY("input %d went away", in[i].number);
            pthread_mutex_lock(&in_lock);
            close(in[i].fd);
            in[i--] = in[--inputs];
            pthread_mutex_unlock(&in_lock);
            mode_down = 0;
            dir(0, 0); dir(1, 0); dir(2, 0); dir(3, 0);
        }
    }
}

/* ---------- windows ---------- */
static int VIDAA_CreateWindow(_THIS, SDL_Window *window)
{
    if (!screen_start())
        return SDL_SetError("the TV's screen layer could not be taken");
    window->x = 0;
    window->y = 0;
    window->w = scr.w;
    window->h = scr.h;
    window->flags |= SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN | SDL_WINDOW_INPUT_FOCUS;
    SDL_SetKeyboardFocus(window);
    SDL_SetMouseFocus(window);
    return 0;
}

static void VIDAA_DestroyWindow(_THIS, SDL_Window *window) {}

/* ---------- drawing without the GPU: SDL's window surface, through a DirectFB window ----------
 * For TVs whose GPU cannot be used, and for programs that only draw in memory: SDL_GetWindowSurface and
 * SDL's software renderer land here. The picture is kept in ordinary memory and copied, on every
 * update, into the surface of a DirectFB window of our own on the same layer; the TV's compositor puts
 * the window on the screen. Two things about it were learned the hard way on the test TV:
 *
 *  - The copy must go into a WINDOW's surface. Writing into the layer's own surface from the processor
 *    hits protected memory there: "Kernel panic: MIUP hit", and the TV restarts.
 *  - The TV only shows a window whose surface has a certain bit (0x20000, "shared") set in the vendor's
 *    private record, and ordinary programs' windows never get it. It is set here by hand, at a position
 *    found on firmware V02.09.50U.Q0311, after checking that the word there holds one of the two values
 *    seen on that firmware; if it holds anything else the path is refused, and nothing is written.
 *    It is put back before the window is destroyed.
 *
 * It needs the 1920x1080 layer, and showing a frame costs about 10 ms against well under 1 ms through
 * the GPU. */
static int VIDAA_CreateWindowFramebuffer(_THIS, SDL_Window *window, Uint32 *format, void **pixels, int *pitch)
{
    static union { DFBWindowDescription w; char room[1024]; } box;
    static union { DFBDisplayLayerConfig c; char room[1024]; } cfg;
    DFBResult r;
    if (!scr.layer)
        return SDL_SetError("no screen");
    if (egl.context)
        return SDL_SetError("this window already draws through the GPU");
    if (scr.changed || scr.w != 1920 || scr.h != 1080)
        return SDL_SetError("drawing without the GPU needs the 1920x1080 layer: set SDL_VIDAA_MODE=1080");
    if (!soft.window) {
        /* the layer's own surface and our control of the layer are for the GPU path: give both back */
        if (scr.surface) { scr.surface->Release(scr.surface); scr.surface = NULL; }
        if (scr.admin) { scr.layer->SetCooperativeLevel(scr.layer, DLSCL_SHARED); scr.admin = 0; }
        memset(&cfg, 0, sizeof(cfg));
        scr.layer->GetConfiguration(scr.layer, &cfg.c);
        soft.swap = ((unsigned)cfg.c.pixelformat & 0x7f) == 37;       /* ABGR: blue and red the other way round */
        if (cfg.c.pixelformat != DSPF_ARGB && cfg.c.pixelformat != DSPF_RGB32 && !soft.swap)
            return SDL_SetError("the layer's pixel format (0x%x) is not 32-bit ARGB or ABGR", (unsigned)cfg.c.pixelformat);
        memset(&box, 0, sizeof(box));
        box.w.flags = DWDESC_POSX | DWDESC_POSY | DWDESC_WIDTH | DWDESC_HEIGHT | DWDESC_PIXELFORMAT | DWDESC_CAPS;
        box.w.caps = DWCAPS_DOUBLEBUFFER;
        box.w.pixelformat = cfg.c.pixelformat;
        box.w.width = scr.w;
        box.w.height = scr.h;
        box.w.posx = 0;
        box.w.posy = 0;
        r = scr.layer->CreateWindow(scr.layer, &box.w, &soft.window);
        if (r != DFB_OK || !soft.window) { soft.window = NULL; return SDL_SetError("no DirectFB window (%d)", (int)r); }
        if (soft.window->GetSurface(soft.window, &soft.surface) != DFB_OK || !soft.surface) {
            soft_close();
            return SDL_SetError("the DirectFB window has no surface");
        }
        soft.window->SetStackingClass(soft.window, DWSC_UPPER);
        soft.window->MoveTo(soft.window, 0, 0);
        {
            char *data = *(char **)soft.surface;
            char *core = data ? *(char **)(data + 104) : NULL;
            unsigned *word = core ? (unsigned *)(core + 216) : NULL;
            if (!word || (*word != 0x18 && *word != 0x08)) {
                unsigned seen_word = word ? *word : 0;
                soft_close();
                return SDL_SetError("this firmware's surface record is not as expected (0x%08x): drawing without the GPU is not known to be safe here", seen_word);
            }
            soft.original = *word;
            soft.forced = word;
            *soft.forced = soft.original | 0x20000;
        }
        SAY("drawing without the GPU: a %dx%d DirectFB window, pixel format 0x%x", scr.w, scr.h, (unsigned)cfg.c.pixelformat);
    }
    SDL_free(soft.pixels);
    soft.pixels = (Uint32 *)SDL_calloc((size_t)scr.w * scr.h, 4);
    if (!soft.pixels)
        return SDL_OutOfMemory();
    *format = SDL_PIXELFORMAT_ARGB8888;
    *pixels = soft.pixels;
    *pitch = scr.w * 4;
    return 0;
}

static int VIDAA_UpdateWindowFramebuffer(_THIS, SDL_Window *window, const SDL_Rect *rects, int numrects)
{
    void *ptr = NULL;
    int row = 0, x, y;
    DFBResult r;
    if (!soft.surface || !soft.pixels)
        return SDL_SetError("no screen");
    r = soft.surface->Lock(soft.surface, DSLF_WRITE, &ptr, &row);
    if (r != DFB_OK || !ptr || row < scr.w * 4) {
        if (r == DFB_OK) soft.surface->Unlock(soft.surface);
        return SDL_SetError("the window's surface cannot be written to (%d, row %d)", (int)r, row);
    }
    for (y = 0; y < scr.h; y++) {
        const Uint32 *s = soft.pixels + (size_t)y * scr.w;
        Uint32 *d = (Uint32 *)((Uint8 *)ptr + (size_t)y * row);
        if (soft.swap)
            for (x = 0; x < scr.w; x++)
                d[x] = 0xff000000u | (s[x] & 0x0000ff00u) | ((s[x] & 0x00ff0000u) >> 16) | ((s[x] & 0x000000ffu) << 16);
        else
            for (x = 0; x < scr.w; x++)
                d[x] = s[x] | 0xff000000u;
    }
    soft.surface->Unlock(soft.surface);
    r = soft.surface->Flip(soft.surface, NULL, DSFLIP_NONE);
    if (r != DFB_OK && !soft.refused++)
        SAY("the TV refused a frame drawn without the GPU (%d)", (int)r);
    if (!soft.shown && !soft.hidden) {             /* the window appears once it has a picture */
        soft.window->SetOpacity(soft.window, 0xff);
        soft.window->RaiseToTop(soft.window);
        soft.shown = 1;
    }
    soft.frames++;
    return r == DFB_OK ? 0 : SDL_SetError("frame refused (%d)", (int)r);
}

static void VIDAA_DestroyWindowFramebuffer(_THIS, SDL_Window *window)
{
    SDL_free(soft.pixels);
    soft.pixels = NULL;
}

static void VIDAA_GetSizeInPixels(_THIS, SDL_Window *window, int *w, int *h) { if (w) *w = scr.w; if (h) *h = scr.h; }
static void VIDAA_SetWindowSize(_THIS, SDL_Window *window) { window->w = scr.w; window->h = scr.h; }
static void VIDAA_SetWindowFullscreen(_THIS, SDL_Window *window, SDL_VideoDisplay *display, SDL_bool fullscreen) {}

/* A settings file, so that a viewer can change the driver's settings (above all SDL_VIDAA_MODE=1080
 * when a program is too slow in 4K) without changing how the program is started. sdl-vidaa.ini is
 * read beside the program, then in $HOME, then from the path in SDL_VIDAA_CONFIG; a later file wins.
 * Each line is NAME=value, where NAME is a driver setting with or without its SDL_VIDAA_ prefix
 * (mode=1080 and SDL_VIDAA_MODE=1080 are the same); an empty value removes the setting. Lines
 * starting with # are notes. A file's settings take the place of the same ones in the environment,
 * so that a package's own defaults (alvidaa's app.json "env") can be changed by the viewer. Only the
 * driver's own settings are read: nothing else in the environment can be changed this way. */
static void settings_file(const char *path)
{
    char line[256];
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof(line), f)) {
        char name[64], *eq, *v, *end;
        size_t i, n;
        for (v = line; *v == ' ' || *v == '\t'; v++)
            ;
        if (*v == '#' || !(eq = strchr(v, '='))) continue;
        for (end = eq; end > v && (end[-1] == ' ' || end[-1] == '\t'); end--)
            ;
        n = (size_t)(end - v);
        if (!strncmp(v, "SDL_VIDAA_", 10) || !strncmp(v, "sdl_vidaa_", 10)) { v += 10; n -= 10; }
        if (n == 0 || n + 11 > sizeof(name)) continue;
        strcpy(name, "SDL_VIDAA_");
        for (i = 0; i < n; i++) {
            char c = v[i];
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) break;
            name[10 + i] = c;
        }
        if (i < n) continue;
        name[10 + n] = 0;
        for (v = eq + 1; *v == ' ' || *v == '\t'; v++)
            ;
        for (end = v + strlen(v); end > v && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'); end--)
            ;
        *end = 0;
        if (*v) setenv(name, v, 1); else unsetenv(name);
        SAY("settings: %s %s%s (from %s)", name, *v ? "= " : "removed", v, path);
    }
    fclose(f);
}

static void settings_load(void)
{
    char path[600], here[512];
    const char *home = getenv("HOME"), *own = getenv("SDL_VIDAA_CONFIG");
    ssize_t n = readlink("/proc/self/exe", here, sizeof(here) - 1);
    here[0 < n ? n : 0] = 0;
    if (n > 0 && strrchr(here, '/')) {
        *strrchr(here, '/') = 0;
        SDL_snprintf(path, sizeof(path), "%s/sdl-vidaa.ini", here);
        settings_file(path);
    }
    if (home && *home && strcmp(home, here)) {
        SDL_snprintf(path, sizeof(path), "%s/sdl-vidaa.ini", home);
        settings_file(path);
    }
    if (own && *own) settings_file(own);
}

static int VIDAA_VideoInit(_THIS)
{
    SDL_DisplayMode mode;
    const char *m;
    settings_load();
    m = getenv("SDL_VIDAA_MODE");
    int hd = m && !strncmp(m, "1080", 4);
    SDL_zero(mode);
    mode.format = SDL_PIXELFORMAT_ARGB8888;
    mode.w = hd ? 1920 : 3840;
    mode.h = hd ? 1080 : 2160;
    mode.refresh_rate = 60;
    if (SDL_AddBasicVideoDisplay(&mode) < 0)
        return -1;
    SDL_AddDisplayMode(&_this->displays[0], &mode);
    {
        const char *e = getenv("SDL_VIDAA_PAD_KEYS");
        pad_keys = e && *e && *e != '0';
        e = getenv("SDL_VIDAA_STATS");
        stats_on = e && *e && *e != '0';
        /* Whether the remote is taken for the program alone. On the stock TV it must be, or the TV's
         * own interface acts on every press behind the program. Under alvidaa's Lane 4 launcher, which
         * gives its apps ALVIDAA_APP_ID, it must not be: the launcher already holds back every key
         * while an app runs, and it sees Home only through the TV's own key route, so taking the
         * remote would also take away its double-Home way out. SDL_VIDAA_GRAB_REMOTE=0 or 1 decides
         * it either way. */
        e = getenv("SDL_VIDAA_GRAB_REMOTE");
        grab_remote = e && *e ? *e != '0' : getenv("ALVIDAA_APP_ID") == NULL;
    }
    {
        const char *e = getenv("SDL_VIDAA_SOFT_HIDDEN");          /* a test switch: draw without the GPU, but never show the window */
        soft.hidden = e && *e && *e != '0';
    }
    inputs_open();
    {
        pthread_t th;
        watcher_stop = 0;
        if (pthread_create(&th, NULL, watcher, NULL) == 0) pthread_detach(th);
    }
    return 0;
}

static int VIDAA_SetDisplayMode(_THIS, SDL_VideoDisplay *display, SDL_DisplayMode *mode) { return 0; }

static void VIDAA_VideoQuit(_THIS)
{
    watcher_stop = 1;
    inputs_close();
    screen_restore();
}

static void VIDAA_DeleteDevice(SDL_VideoDevice *device) { SDL_free(device); }

static SDL_VideoDevice *VIDAA_CreateDevice(void)
{
    SDL_VideoDevice *device = (SDL_VideoDevice *)SDL_calloc(1, sizeof(SDL_VideoDevice));
    if (!device) { SDL_OutOfMemory(); return NULL; }
    device->VideoInit = VIDAA_VideoInit;
    device->VideoQuit = VIDAA_VideoQuit;
    device->SetDisplayMode = VIDAA_SetDisplayMode;
    device->PumpEvents = VIDAA_PumpEvents;
    device->CreateSDLWindow = VIDAA_CreateWindow;
    device->DestroyWindow = VIDAA_DestroyWindow;
    device->SetWindowSize = VIDAA_SetWindowSize;
    device->SetWindowFullscreen = VIDAA_SetWindowFullscreen;
    device->GetWindowSizeInPixels = VIDAA_GetSizeInPixels;
    device->CreateWindowFramebuffer = VIDAA_CreateWindowFramebuffer;
    device->UpdateWindowFramebuffer = VIDAA_UpdateWindowFramebuffer;
    device->DestroyWindowFramebuffer = VIDAA_DestroyWindowFramebuffer;
    device->GL_GetDrawableSize = VIDAA_GetSizeInPixels;
    device->GL_LoadLibrary = VIDAA_GL_LoadLibrary;
    device->GL_GetProcAddress = VIDAA_GL_GetProcAddress;
    device->GL_UnloadLibrary = VIDAA_GL_UnloadLibrary;
    device->GL_CreateContext = VIDAA_GL_CreateContext;
    device->GL_MakeCurrent = VIDAA_GL_MakeCurrent;
    device->GL_SetSwapInterval = VIDAA_GL_SetSwapInterval;
    device->GL_GetSwapInterval = VIDAA_GL_GetSwapInterval;
    device->GL_SwapWindow = VIDAA_GL_SwapWindow;
    device->GL_DeleteContext = VIDAA_GL_DeleteContext;
    device->free = VIDAA_DeleteDevice;
    return device;
}

VideoBootStrap VIDAA_bootstrap = {
    "vidaa", "Hisense VIDAA TV (DirectFB layer, EGL on Mali)",
    VIDAA_CreateDevice,
    NULL
};

#endif /* SDL_VIDEO_DRIVER_VIDAA */
