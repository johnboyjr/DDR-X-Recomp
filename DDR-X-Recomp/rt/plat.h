/* DDR X recomp runtime - platform layer (window, input, audio, time, fibers).
 * One file per system: plat_win32.c (Windows: Win32 window, keyboard + XInput, waveOut)
 * and plat_posix.c (Linux: X11 window if available, otherwise no window). */
#pragma once
#include <stdint.h>

void   plat_init(const char *title, int w, int h);
void   plat_present(const uint32_t *rgba, int w, int h);   /* RGBA8 pixels, row by row */
int    plat_quit_requested(void);
/* PS2 pad buttons currently held (1 = pressed), same bit order as the pad's 16-bit word:
 * 0x0001 SELECT 0x0008 START 0x0010 UP 0x0020 RIGHT 0x0040 DOWN 0x0080 LEFT
 * 0x0100 L2 0x0200 R2 0x0400 L1 0x0800 R1 0x1000 TRIANGLE 0x2000 CIRCLE 0x4000 CROSS 0x8000 SQUARE */
uint16_t plat_buttons(int port);
extern volatile int plat_capture_req;                  /* F12 pressed: gs.c records the next frames (capture_NN.gif) */
void   plat_audio_init(int rate);
void   plat_audio_push(const int16_t *stereo, int frames);  /* interleaved L,R */
int    plat_audio_queued(void);                             /* frames waiting to play */
int    plat_audio_losses(double *full_ms, double *refused_ms, int *gaps);   /* sound lost since the last call (ms thrown away with every buffer busy, ms refused by the driver, gaps); 0 = not tracked */
double plat_time(void);                                     /* seconds, monotonic */
void   plat_sleep(double sec);
void   plat_sleep_exact(double sec);
/* put the finished file tmp in place of dst in one step: dst is either the old file or the
 * new one, never missing (Windows: MoveFileEx, replacing; elsewhere rename). 1 if done. */
int    plat_replace_file(const char *tmp, const char *dst);   /* the same, ending on the clock (for a picture that is due) */

/* cooperative threads for the game's EE threads */
typedef struct plat_fiber plat_fiber;
/* OpenGL (GPU renderer): make a 3.3+ core context; 0 = not available (software renderer) */
void plat_set_title(const char *text);
int  plat_gl_init(void);
void *plat_gl_proc(const char *name);
int  plat_gl_begin_present(int *w, int *h);   /* window size; 0 = no window to show in */
void plat_gl_end_present(void);              /* swap, messages, title */
plat_fiber *plat_fiber_main(void);                          /* the current (main) thread as a fiber */
plat_fiber *plat_fiber_new(void (*fn)(int), int arg, int stack_bytes);
void   plat_fiber_switch(plat_fiber *from, plat_fiber *to);
