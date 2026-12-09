/* DDR X recomp runtime - platform layer for Linux (used for testing).
 * Window: X11 if DISPLAY is set (build with -DHAVE_X11 -lX11), otherwise none.
 * Keys: arrows = d-pad, Enter = START, Backspace = SELECT, X = CROSS, S = CIRCLE,
 * A = SQUARE, D = TRIANGLE, Q/W = L1/R1. Audio: written to DDRX_WAV if set, else dropped.
 * Fibers: ucontext. */
#define _GNU_SOURCE
#include "plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#ifdef HAVE_X11
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#endif

/* set by the Windows F12 key; here only so the shared code links */
volatile int plat_capture_req;
double plat_time(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec + ts.tv_nsec * 1e-9; }
/* DDRX_COARSESLEEP=1 (testing only): sleep at least 1.5 ms, like Windows Sleep(1) */
void plat_sleep(double s) { if (s <= 0) return; { static int c = -1; if (c < 0) { const char *e = getenv("DDRX_COARSESLEEP"); c = e && *e == '1'; } if (c && s < 0.0015) s = 0.0015; } struct timespec ts = { (time_t)s, (long)((s - (time_t)s) * 1e9) }; nanosleep(&ts, 0); }
/* (Linux test build: the plain sleep is already exact enough) */
void plat_sleep_exact(double s) { plat_sleep(s); }
/* put the finished file tmp in place of dst in one step (rename replaces it on Linux) */
int plat_replace_file(const char *tmp, const char *dst) { return rename(tmp, dst) == 0; }

/* ---------------------------------------------------------------- window */
#ifdef HAVE_X11
static Display *dpy; static Window win; static XImage *img; static GC gc; static int ww, wh, quit;
static uint16_t keys;
/* X11 key -> PS2 pad bit (the list is at the top of this file) */
static uint16_t keybit(KeySym k) {
    switch (k) {
    case XK_Up: return 0x0010; case XK_Right: return 0x0020; case XK_Down: return 0x0040; case XK_Left: return 0x0080;
    case XK_Return: return 0x0008; case XK_BackSpace: return 0x0001;
    case XK_x: return 0x4000; case XK_s: return 0x2000; case XK_a: return 0x8000; case XK_d: return 0x1000;
    case XK_q: return 0x0400; case XK_w: return 0x0800;
    }
    return 0;
}
#endif
/* open the test window, if there is a display */
void plat_init(const char *title, int w, int h) {
#ifdef HAVE_X11
    if (!getenv("DISPLAY") || !(dpy = XOpenDisplay(0))) return;
    ww = w; wh = h;
    win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, w, h, 0, 0, 0);
    XStoreName(dpy, win, title);
    XSelectInput(dpy, win, KeyPressMask | KeyReleaseMask | StructureNotifyMask);
    Atom del = XInternAtom(dpy, "WM_DELETE_WINDOW", False); XSetWMProtocols(dpy, win, &del, 1);
    XMapWindow(dpy, win);
    gc = XCreateGC(dpy, win, 0, 0);
    img = XCreateImage(dpy, DefaultVisual(dpy, 0), 24, ZPixmap, 0, malloc(w * h * 4), w, h, 32, 0);
#else
    (void)title; (void)w; (void)h;
#endif
}
/* take in key presses / releases and the window's close button */
static void pump(void) {
#ifdef HAVE_X11
    if (!dpy) return;
    while (XPending(dpy)) {
        XEvent e; XNextEvent(dpy, &e);
        if (e.type == KeyPress) keys |= keybit(XLookupKeysym(&e.xkey, 0));
        else if (e.type == KeyRelease) keys &= ~keybit(XLookupKeysym(&e.xkey, 0));
        else if (e.type == ClientMessage) quit = 1;
    }
#endif
}
/* show a finished picture from the software renderer in the window */
void plat_present(const uint32_t *rgba, int w, int h) {
#ifdef HAVE_X11
    if (!dpy) return;
    uint32_t *d = (uint32_t *)img->data;
    for (int y = 0; y < wh && y < h; y++) for (int x = 0; x < ww && x < w; x++) {
        uint32_t c = rgba[y * w + x];
        d[y * ww + x] = ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF);   /* RGBA -> X11 BGRX */
    }
    XPutImage(dpy, win, gc, img, 0, 0, 0, 0, ww, wh);
    XFlush(dpy);
    pump();
#else
    (void)rgba; (void)w; (void)h;
#endif
}
/* 1 once the window was closed */
int plat_quit_requested(void) {
#ifdef HAVE_X11
    return quit;
#else
    return 0;
#endif
}
/* pad buttons held right now (keyboard = player 1 only) */
uint16_t plat_buttons(int port) {
#ifdef HAVE_X11
    pump(); return port == 0 ? keys : 0;
#else
    (void)port; return 0;
#endif
}

/* ---------------------------------------------------------------- audio (test: WAV file) */
static FILE *wav; static long wav_frames; static int wav_rate;
/* (re)write the 44-byte WAV header with the length so far: 16-bit stereo */
static void wav_header(void) {
    if (!wav) return;
    long data = wav_frames * 4; fseek(wav, 0, SEEK_SET);
    uint32_t h[11] = { 0x46464952, (uint32_t)(36 + data), 0x45564157, 0x20746D66, 16, 0x00020001, (uint32_t)wav_rate,
                       (uint32_t)wav_rate * 4, 0x00100004, 0x61746164, (uint32_t)data };
    fwrite(h, 4, 11, wav); fseek(wav, 0, SEEK_END); fflush(wav);
}
/* sound goes to the file named by DDRX_WAV, or nowhere */
void plat_audio_init(int rate) {
    wav_rate = rate;
    const char *p = getenv("DDRX_WAV");
    if (p && (wav = fopen(p, "wb"))) wav_header();
}
/* add sound frames (left, right) to the file; the header is refreshed about every 64K frames so a killed run still leaves a playable file */
void plat_audio_push(const int16_t *s, int frames) {
    if (!wav) return;
    fwrite(s, 4, frames, wav); wav_frames += frames;
    if ((wav_frames & 0xFFFF) < (long)frames) wav_header();
}
/* -1 = no sound card queue to report */
int plat_audio_queued(void) { return -1; }
/* nothing is ever lost writing to a file: not tracked */
int plat_audio_losses(double *full_ms, double *refused_ms, int *gaps) { *full_ms = *refused_ms = 0; *gaps = 0; return 0; }
int plat_audio_target(void) { return 0; }            /* not tracked here */

/* ---------------------------------------------------------------- fibers */
struct plat_fiber { ucontext_t uc; };
/* fibers: one per game thread, switched by hand (kernel.c). The first is the thread the program started on. */
plat_fiber *plat_fiber_main(void) { plat_fiber *f = calloc(1, sizeof *f); getcontext(&f->uc); return f; }
/* a new fiber with its own stack that will start in fn(arg) */
plat_fiber *plat_fiber_new(void (*fn)(int), int arg, int stack) {
    plat_fiber *f = calloc(1, sizeof *f);
    getcontext(&f->uc);
    f->uc.uc_stack.ss_sp = malloc(stack); f->uc.uc_stack.ss_size = stack; f->uc.uc_link = 0;
    makecontext(&f->uc, (void (*)(void))fn, 1, arg);
    return f;
}
/* save where "from" is and carry on in "to" */
void plat_fiber_switch(plat_fiber *from, plat_fiber *to) { swapcontext(&from->uc, &to->uc); }

/* ---------------------------------------------------------------- OpenGL through EGL (headless:
 * used for testing the GPU renderer without a window; Mesa's llvmpipe works). Loaded with dlopen. */
#include <dlfcn.h>
static void *(*egl_proc)(const char *);
/* create an OpenGL context without a window; 0 if this machine can't */
int plat_gl_init(void) {
    if (!getenv("EGL_PLATFORM")) setenv("EGL_PLATFORM", "surfaceless", 0);   /* no window here */
    void *lib = dlopen("libEGL.so.1", RTLD_NOW); if (!lib) return 0;
    void *(*getdisp)(void *) = dlsym(lib, "eglGetDisplay");
    unsigned (*init)(void *, int *, int *) = dlsym(lib, "eglInitialize");
    unsigned (*bind)(unsigned) = dlsym(lib, "eglBindAPI");
    unsigned (*choose)(void *, const int *, void **, int, int *) = dlsym(lib, "eglChooseConfig");
    void *(*mkctx)(void *, void *, void *, const int *) = dlsym(lib, "eglCreateContext");
    unsigned (*cur)(void *, void *, void *, void *) = dlsym(lib, "eglMakeCurrent");
    egl_proc = dlsym(lib, "eglGetProcAddress");
    if (!getdisp || !init || !bind || !choose || !mkctx || !cur || !egl_proc) return 0;
    void *d = getdisp(0); int ma, mi; if (!d || !init(d, &ma, &mi)) return 0;
    bind(0x30A2);
    int ca[] = { 0x3033, 0x0001, 0x3040, 0x0008, 0x3038 }; void *c; int n;
    if (!choose(d, ca, &c, 1, &n) || !n) return 0;
    int cx[] = { 0x3098, 3, 0x30FB, 3, 0x30FD, 1, 0x3038 };
    void *ctx = mkctx(d, c, 0, cx); if (!ctx) return 0;
    return cur(d, 0, 0, ctx) ? 1 : 0;
}
/* look up an OpenGL function by name */
void *plat_gl_proc(const char *name) { return egl_proc ? egl_proc(name) : 0; }
/* nothing to show on: the GPU renderer's picture is only read back for test screenshots */
int plat_gl_begin_present(int *w, int *h) { (void)w; (void)h; return 0; }
/* (as above) */
void plat_gl_end_present(void) {}
/* no title bar to update */
void plat_set_title(const char *text) { (void)text; }
