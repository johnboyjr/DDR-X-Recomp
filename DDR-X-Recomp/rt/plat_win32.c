/* DDR X recomp runtime - platform layer for Windows.
 * Window: plain Win32 + GDI (StretchDIBits), scaled to the window size.
 * Input: keyboard (arrows = d-pad, Enter = START, Backspace = SELECT, X = CROSS,
 * S = CIRCLE, A = SQUARE, D = TRIANGLE, Q/W = L1/R1) plus the first XInput pad
 * (xinput1_4 / xinput9_1_0 loaded at run time, so no SDK library is needed).
 * Audio: waveOut, 16-bit stereo. Threads for the game: Win32 fibers.
 * PC options menu: Tab (see the "PC options menu" section near the end of this file).
 * No extra libraries: links with user32, gdi32, winmm. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include "plat.h"

/* Laptops with two graphics chips (Intel built-in + NVIDIA or AMD): these two exported
 * values ask the drivers to run us on the fast chip. Without them Windows picked the Intel
 * one (log.txt said "GPU renderer: Intel(R) UHD Graphics" on a laptop with an NVIDIA card).
 * Windows Settings -> System -> Display -> Graphics can still override it per program. */
__declspec(dllexport) DWORD NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;

/* ---------------------------------------------------------------- time */
static double raw_time(void) {
    static LARGE_INTEGER f; LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}
/* The game's clock: real time minus the time spent in the PC options menu (Tab), so the game
 * and its music timing carry on from where they were when the menu closes. */
static double menu_time_total;
double plat_time(void) { return raw_time() - menu_time_total; }

/* ---------------------------------------------------------------- PC options (Tab menu) values
 * Saved in ddrx_settings.ini next to run.bat (written when the menu closes). A DDRX_...
 * switch given on the command line still wins over the saved value at start-up. */
static int opt_fullscreen = 0, opt_vsync = 0, opt_scale = 2, opt_volume = 100, opt_audioms = 25, opt_showfps = 1;
extern int rt_opt_reverb, rt_opt_limiter;               /* spu2.c: 1 on, 0 off, -1 not set */
extern int rt_opt_fps_overlay;                          /* gs.c: frame rate on screen, top left (1 on, 0 off, -1 not set) */
extern int rt_opt_unlock_all;                           /* rt.c: 1 = every song, 2 = everything reads as unlocked (the save is not changed) */
extern const char *rt_iso_path;                         /* rt.c: the disc image in use */
extern int rt_wheel_request;                            /* wheels.c: -2 next / -3 previous song wheel */
int rt_wheel_pending(void), rt_wheel_count(void); const char *rt_wheel_pending_name(void), *rt_wheel_name(void); void rt_wheel_boot_name(const char *);
extern int rt_opt_center;                               /* rt.c: centre the arrows when one player plays single */
extern int rt_opt_ghost;                                /* rt.c: the ghost (your best run replayed): 0 off, 1 on the P2 side, 2 on the P1 side */
extern char rt_profile[2][24];                          /* rt.c: each side's profile ("" = none) */
extern void rt_profiles_changed(void);                  /* wheels.c: the scores follow the profile (from the next song list) */
/* ---- profiles (Profiles page): the folders in profiles\, a name per side. A new one is typed
 * on the page (letters, digits, space, - and _; up to 16) and its folder made at once. */
static char prof_list[32][24]; static int prof_n;
static char prof_typing[24]; static int prof_entry;     /* typing a new profile's name */
static void prof_scan(void) {
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA("profiles\\*", &fd); prof_n = 0;
    if (h == INVALID_HANDLE_VALUE) return;
    do { if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != '.' && strlen(fd.cFileName) < 24 && prof_n < 32) snprintf(prof_list[prof_n++], 24, "%s", fd.cFileName); }
    while (FindNextFileA(h, &fd));
    FindClose(h);
}
static void prof_cycle(int side, int dir) {             /* none -> each profile -> none */
    prof_scan();
    int cur = -1; for (int i = 0; i < prof_n; i++) if (!_stricmp(prof_list[i], rt_profile[side])) cur = i;
    for (int tries = 0; tries <= prof_n; tries++) {
        cur += dir ? dir : 1; if (cur >= prof_n) cur = -1; if (cur < -1) cur = prof_n - 1;
        if (cur < 0 || _stricmp(prof_list[cur], rt_profile[side ^ 1])) break;   /* (not the one the other side has) */
    }
    snprintf(rt_profile[side], sizeof rt_profile[side], "%s", cur < 0 ? "" : prof_list[cur]);
    rt_profiles_changed();
}
extern int rt_opt_earlylate;                            /* rt.c: EARLY / LATE on screen: 0 off, 1 on except MARVELOUS, 2 all */
extern int rt_opt_offset_ms, rt_opt_stats;              /* rt.c: timing offset (ms) and the timing breakdown after songs (Timing page) */
int rt_stats_sum(int p, double *avg, double *sd, int *early, int *late);   /* rt.c: a player's last song in numbers */
int rt_stats_median(double *med);                        /* rt.c: the last song's median timing (both players) */
void rt_cal_arm(int on); int rt_cal_status(int *marks), rt_cal_autoplay_setting(void);   /* rt.c: the phone test in a song */
extern int rt_opt_autoplay, rt_opt_ap_share[5];         /* rt.c: autoplay on/off and the shares of MARVELOUS PERFECT GREAT GOOD MISS */
/* lights.c: pad lights on an Ultimarc board (I-PAC Ultimate I/O, PacLED64, PacDrive...) */
extern int rt_light_pin[8], rt_lights_on, rt_light_test;
void rt_lights_buttons(int port, unsigned buttons), rt_lights_init(void), rt_lights_shutdown(void), rt_lights_rescan(void);
const char *rt_lights_board(void); int rt_lights_pins(void);
static const char *light_names[8] = { "p1_left", "p1_down", "p1_up", "p1_right", "p2_left", "p2_down", "p2_up", "p2_right" };
static int menu_open; static void menu_run(void); static void menu_key(WPARAM vk);
static void load_settings(int keys_part); static int fps_screen_on(void);
/* Sleep() works in whole milliseconds: ask for 1 ms timer precision once, and never sleep 0 ms
 * for a positive wait (that returned at once and made the EE kernel spin).
 * Hiccup hunt (measured on the player's PC, log.txt): two frames in one song took 69 and 76 ms
 * with 58 and 66 ms of that inside this Sleep, which had been asked for at most ~16 ms - so
 * Windows woke the game late. To make that less likely (assumed to help, not yet measured):
 * the game runs one priority step above normal, Windows is told not to power-throttle it, and
 * the last millisecond of each wait is spent checking the clock instead of sleeping.
 * A wake-up more than 8 ms late is logged, at most 200 times. */
/* Steadier frame times (added for the 120 fps arrows, where the in-between picture has to
 * come half way between two others): Sleep() can't wait less than a millisecond and often
 * takes two, and the kernel's wait loop asks for sub-millisecond waits all the time (the
 * game's 0.44 ms clock timer), so every V-blank came 0-2 ms late, a different amount each
 * frame. Windows 10 (1803) and later have a timer that waits to about a tenth of a
 * millisecond; it is used when there is one (the log says which), the old way otherwise.
 * DDRX_HRTIMER=0 turns it off. plat_sleep_exact (for a picture that is due) stops the
 * timer half a millisecond early and checks the clock for the rest; plat_sleep just waits.
 * NOT YET MEASURED on a PC: written from the documented behaviour of that timer. */
double plat_time(void);
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static HANDLE hr_timer;
/* wait s seconds; exact = end on the clock (first call also sets the 1 ms timer precision, priority and no power throttling) */
static void sleep_impl(double s, int exact) {
    static int once;
    if (!once) { once = 1; timeBeginPeriod(1);
        { const char *e = getenv("DDRX_HRTIMER");
          if (!(e && *e == '0')) hr_timer = CreateWaitableTimerExW(0, 0, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
          fprintf(stderr, "[sleep] waits use %s\n", hr_timer ? "the high-resolution timer" : "Sleep() in whole milliseconds (no high-resolution timer here)"); }
        SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
#ifdef PROCESS_POWER_THROTTLING_CURRENT_VERSION
        { PROCESS_POWER_THROTTLING_STATE st; memset(&st, 0, sizeof st);
          st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
          st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED; st.StateMask = 0;      /* 0 = never throttle */
          SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st); }
#endif
    }
    if (s <= 0) return;
    double t0 = plat_time(), end = t0 + s;
    if (hr_timer) {
        double w = exact ? s - 0.0005 : s;
        LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(w * 1e7);   /* (in 100 ns steps, negative = from now) */
        if (w > 0.00005 && due.QuadPart < 0 && SetWaitableTimer(hr_timer, &due, 0, 0, 0, FALSE))
            WaitForSingleObject(hr_timer, (DWORD)(s * 1000.0) + 100);
        else if (!exact) SwitchToThread();
    } else {
        DWORD ms = (DWORD)(s * 1000.0);
        if (ms >= 2) Sleep(ms - 1);
        else if (s < 0.0005 || !exact) { Sleep(1); return; }   /* a short wait that needn't be exact: one plain 1 ms sleep, as before */
        exact = 1;                                         /* (otherwise finished on the clock, as before) */
    }
    { double late = plat_time() - end; static int n;
      if (late > 0.008 && n++ < 200) fprintf(stderr, "[sleep] Windows woke the game %.0f ms late (asked for %.0f ms) at %.1f s\n", late * 1000, s * 1000, plat_time()); }
    if (exact) while (plat_time() < end) SwitchToThread();   /* the last part, on the clock */
}
/* put the finished file tmp in place of dst in one step (memory card saves, scores, ghosts) */
int plat_replace_file(const char *tmp, const char *dst) {
    return MoveFileExA(tmp, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}
/* an ordinary wait (may end a little late) */
void plat_sleep(double s) { sleep_impl(s, 0); }
/* a wait for a picture that is due: ends on the clock */
void plat_sleep_exact(double s) { sleep_impl(s, 1); }

/* ---------------------------------------------------------------- window */
static HWND hwnd; static int quit; static uint16_t keys[2];
static uint8_t kdown[256];                                    /* which keys are down now (key_event): the buttons come from all of them */
static BITMAPINFO bmi; static uint32_t *bgra; static int bw, bh;
/* Keyboard -> PS2 buttons, per player. Defaults (player 1): arrows, Enter START, Backspace
 * SELECT, X Cross, S Circle, A Square, D Triangle, Q L1, W R1. Dance mats that show up as a
 * keyboard: change or add keys in controls.ini (see load_controls). */
static uint16_t keymap[2][256];
volatile int plat_capture_req;
/* the keys that switch song wheels: [0] next, [1] previous (0 = none). Set in the Tab menu,
 * saved in ddrx_settings.ini as wheel_key_next / wheel_key_prev. A key that is also a game
 * button (keymap) stays a game button. */
static int wheel_key[2] = { VK_F2, VK_F3 };
/* the built-in keyboard layout (used until controls.ini or the Tab menu changes it): player 1 on the arrow keys, the list is in the README */
static void default_keys(void) {
    uint16_t *m = keymap[0];
    m[VK_UP] = 0x0010; m[VK_RIGHT] = 0x0020; m[VK_DOWN] = 0x0040; m[VK_LEFT] = 0x0080;
    m[VK_RETURN] = 0x0008; m[VK_BACK] = 0x0001;
    m['X'] = 0x4000; m['S'] = 0x2000; m['A'] = 0x8000; m['D'] = 0x1000; m['Q'] = 0x0400; m['W'] = 0x0800;
}
static int padtest = -1;
static void load_controls(void);
/* a key went down or up: set / clear the PS2 buttons mapped to it for each player (DDRX_PADTEST=1 logs the codes) */
static void key_event(WPARAM k, int down) {
    if (k >= 256) return;
    if (padtest < 0) { const char *e = getenv("DDRX_PADTEST"); padtest = e && *e == '1'; }
    if (down && padtest) { char nm[32] = ""; GetKeyNameTextA((LONG)(MapVirtualKeyA((UINT)k, 0) << 16), nm, sizeof nm);
        fprintf(stderr, "[pad] pressed key %s (code %u)\n", nm, (unsigned)k); }
    /* Each physical key is tracked, and a button is held while ANY key mapped to it is down.
     * Before, letting go of one key let go of its buttons even with another key for the same
     * button still held (A and Left both on Left: hold Left, press A, let go of A -> Left let
     * go - an NG in a freeze). Found by a code review. */
    kdown[k] = (uint8_t)down;
    for (int p = 0; p < 2; p++) {
        uint16_t b = 0;
        for (int i = 0; i < 256; i++) if (kdown[i]) b |= keymap[p][i];
        keys[p] = b;
    }
}
/* every key counted as up (focus lost, the menu opened or closed) */
static void keys_clear(void) { memset(kdown, 0, sizeof kdown); keys[0] = keys[1] = 0; }
/* ---- the lag checker (Tab menu "Lag check", and a [lag] line in log.txt every 10 s).
 * What it can time on the PC side, for each step press:
 *   - how often the game reads the pads/keys (a press waits for the next read: up to that
 *     long, about half of it on average)
 *   - from that read to the end of showing the next picture (the game's frame + drawing +
 *     handing the picture over, SwapBuffers included)
 *   - how long the hand-over alone takes (long = waiting for the screen's refresh)
 *   - how far ahead the sound is queued (the music reaches the speakers that much later)
 * What it can't see: the keyboard/encoder's own delay, Windows' sound driver, and the screen's
 * own processing - those come on top. */
static double lag_press;                                 /* a press the game has read, waiting for its picture (0 none) */
static double lag_sum, lag_max; static int lag_n;        /* read -> shown, per press */
static double rd_last, rd_sum, rd_max; static int rd_n;  /* gaps between pad reads */
static double sw_sum, sw_max; static int sw_n;           /* SwapBuffers / StretchDIBits time */
static double lag_t0; static char lag_text[160] = "play a few steps first";
static double precise_sum; static int precise_n;          /* precise step timing, for the [lag] line: real press -> the game's read */
static double raw_time(void);
static void lag_frame_shown(double t_before, double t_after) {   /* after each picture is handed over */
    double sw = t_after - t_before; sw_sum += sw; sw_n++; if (sw > sw_max) sw_max = sw;
    if (lag_press) { double d = t_after - lag_press; lag_sum += d; lag_n++; if (d > lag_max) lag_max = d; lag_press = 0; }
    if (!lag_t0) lag_t0 = t_after;
    if (t_after - lag_t0 >= 10.0) {                      /* every 10 s: sum it up */
        extern int plat_audio_target(void);
        double rd = rd_n ? rd_sum / rd_n * 1000 : 0, show = lag_n ? lag_sum / lag_n * 1000 : 0, snd = plat_audio_target() / 48.0;
        if (lag_n) snprintf(lag_text, sizeof lag_text, "%d presses: about %.0f ms (read every %.0f, picture %.0f, worst %.0f) - sound %.0f ms behind",
                            lag_n, rd / 2 + show, rd, show, lag_max * 1000, snd);
        { extern int rt_opt_precise; extern unsigned rt_precise_n, rt_precise_units;   /* precise step timing: how much it moved the judged presses */
          if (rt_opt_precise && precise_n) fprintf(stderr, "[lag] precise step timing: %d arrow presses read %.1f ms after they really went down on average; %u judged steps moved back %.1f ms on average\n",
                  precise_n, precise_sum / precise_n * 1000, rt_precise_n, rt_precise_n ? rt_precise_units * 1000.0 / 150.0 / rt_precise_n : 0.0);
          precise_sum = 0; precise_n = 0; rt_precise_n = rt_precise_units = 0; }
        fprintf(stderr, "[lag] %d step presses in 10 s: pads read every %.1f ms (worst gap %.1f) -> a press waits %.1f ms on average;"
                " read -> picture shown %.1f ms on average (worst %.1f); handing the picture over %.1f ms (worst %.1f);"
                " sound queued %.0f ms ahead. About %.0f ms from a press to the screen, plus the keyboard and screen's own delay.\n",
                lag_n, rd, rd_max * 1000, rd / 2, show, lag_max * 1000, sw_n ? sw_sum / sw_n * 1000 : 0, sw_max * 1000, snd, rd / 2 + show);
        lag_sum = lag_max = rd_sum = rd_max = sw_sum = sw_max = 0; lag_n = rd_n = sw_n = 0; lag_t0 = t_after;
    }
}
/* F11 or Alt+Enter: borderless full screen on / off */
static int fullscreen; static WINDOWPLACEMENT oldplace;
/* Alt+Enter / the menu: borderless full screen on the window's monitor and back to the remembered window */
static void toggle_fullscreen(HWND h) {
    LONG st = GetWindowLongA(h, GWL_STYLE);
    if (!fullscreen) {
        MONITORINFO mi; mi.cbSize = sizeof mi;
        oldplace.length = sizeof oldplace; GetWindowPlacement(h, &oldplace);
        GetMonitorInfoA(MonitorFromWindow(h, MONITOR_DEFAULTTOPRIMARY), &mi);
        SetWindowLongA(h, GWL_STYLE, st & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        fullscreen = 1;
    } else {
        SetWindowLongA(h, GWL_STYLE, st | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(h, &oldplace);
        SetWindowPos(h, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        fullscreen = 0;
    }
}
/* the game window's messages: keys (Tab menu, F2 / F3 song wheel, F12 capture, F11 or Alt+Enter full screen, everything else to the pad map), close, focus loss (all keys released) */
static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (menu_open) {                                      /* the options menu has the keyboard */
        if (m == WM_KEYDOWN) { menu_key(w); return 0; }
        if (m == WM_KEYUP) return 0;
    }
    switch (m) {
    case WM_CLOSE: quit = 1; return 0;
    case WM_SYSKEYDOWN: if (w == VK_RETURN) { toggle_fullscreen(h); return 0; } break;
    case WM_KEYDOWN: if (w == VK_F11) { toggle_fullscreen(h); return 0; }
        if (w == VK_TAB && !keymap[0][VK_TAB] && !keymap[1][VK_TAB]) { if (!(l & 0x40000000)) menu_run(); return 0; }   /* Tab (unless mapped to a button): PC options menu; bit 30 = key repeat */
        if (w && (w == (WPARAM)wheel_key[0] || w == (WPARAM)wheel_key[1]) && !keymap[0][w] && !keymap[1][w]) {   /* F2 / F3 (or the keys set in the menu): next / previous song wheel (converted packs, wheels.c) */
            if (!(l & 0x40000000)) rt_wheel_request = w == (WPARAM)wheel_key[0] ? -2 : -3;
            return 0;
        }
        if (w == VK_F12 && !keymap[0][VK_F12] && !keymap[1][VK_F12]) { plat_capture_req = 1; return 0; }   /* F12 (unless mapped in controls.ini): capture for a bug report */
        key_event(w, 1); return 0;
    case WM_KEYUP: key_event(w, 0); return 0;
    case WM_KILLFOCUS: keys_clear(); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}
/* read the saved options, start the pad lights, create the game window */
void plat_init(const char *title, int w, int h) {
    load_settings(0);
    rt_lights_init(); atexit(rt_lights_shutdown);         /* pad lights (lights.c): own thread; switched off again on the way out */
    if (rt_opt_fps_overlay < 0) rt_opt_fps_overlay = fps_screen_on();   /* default: on (DDRX_SHOWFPS=0 turns it off) */
    WNDCLASSA wc; memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleA(0); wc.lpszClassName = "ddrx";
    wc.hCursor = LoadCursor(0, IDC_ARROW);
    RegisterClassA(&wc);
    RECT r = { 0, 0, w * 2, h * 2 };                      /* start at 2x size */
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd = CreateWindowA("ddrx", title, WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT,
                         r.right - r.left, r.bottom - r.top, 0, 0, wc.hInstance, 0);
    if (hwnd && opt_fullscreen) toggle_fullscreen(hwnd);  /* saved by the options menu */
}
/* handle the window messages that are waiting (keys arrive here, through wndproc) */
static void pump(void) {
    MSG msg;
    while (PeekMessageA(&msg, 0, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
}
static void fps_title(void);
/* software renderer: stretch a finished picture onto the window */
void plat_present(const uint32_t *rgba, int w, int h) {
    if (!hwnd) return;
    if (w != bw || h != bh) {
        free(bgra); bgra = malloc((size_t)w * h * 4); bw = w; bh = h;
        memset(&bmi, 0, sizeof bmi);
        bmi.bmiHeader.biSize = sizeof bmi.bmiHeader; bmi.bmiHeader.biWidth = w; bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
    }
    for (int i = 0; i < w * h; i++) { uint32_t c = rgba[i]; bgra[i] = ((c & 0xFF) << 16) | (c & 0xFF00) | ((c >> 16) & 0xFF); }
    RECT cr; GetClientRect(hwnd, &cr);
    HDC dc = GetDC(hwnd);
    SetStretchBltMode(dc, COLORONCOLOR);
    /* keep the PS2's 4:3 picture shape; black bars at the sides or top/bottom */
    int cw = cr.right, ch = cr.bottom, dw = cw, dh = ch;
    if (cw * 3 > ch * 4) dw = ch * 4 / 3; else dh = cw * 3 / 4;
    int dx = (cw - dw) / 2, dy = (ch - dh) / 2;
    if (dx > 0) { PatBlt(dc, 0, 0, dx, ch, BLACKNESS); PatBlt(dc, dx + dw, 0, cw - dx - dw, ch, BLACKNESS); }
    if (dy > 0) { PatBlt(dc, 0, 0, cw, dy, BLACKNESS); PatBlt(dc, 0, dy + dh, cw, ch - dy - dh, BLACKNESS); }
    double t_sw = raw_time();
    StretchDIBits(dc, dx, dy, dw, dh, 0, 0, w, h, bgra, &bmi, DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(hwnd, dc);
    lag_frame_shown(t_sw, raw_time());
    pump();
    fps_title();
}
void plat_set_title(const char *text) { if (hwnd) SetWindowTextA(hwnd, opt_showfps ? text : "DDR X recomp"); }   /* the title text carries the frame rate */
static void fps_title(void) {}
/* 1 once the window was closed or Quit was chosen in the menu */
int plat_quit_requested(void) { return quit; }

/* ---------------------------------------------------------------- OpenGL (WGL) for the GPU renderer */
static HDC gldc; static HGLRC glrc; static HMODULE gllib;
typedef HGLRC (WINAPI *PFNWGLCREATECONTEXTATTRIBS)(HDC, HGLRC, const int *);
typedef BOOL (WINAPI *PFNWGLSWAPINTERVAL)(int);
static PFNWGLSWAPINTERVAL swap_interval;                /* kept so the options menu can switch VSync */
int plat_gl_init(void) {
    if (!hwnd) return 0;
    gldc = GetDC(hwnd);
    PIXELFORMATDESCRIPTOR pfd; memset(&pfd, 0, sizeof pfd);
    pfd.nSize = sizeof pfd; pfd.nVersion = 1; pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA; pfd.cColorBits = 32; pfd.cDepthBits = 24; pfd.iLayerType = PFD_MAIN_PLANE;
    int pf = ChoosePixelFormat(gldc, &pfd); if (!pf || !SetPixelFormat(gldc, pf, &pfd)) return 0;
    HGLRC tmp = wglCreateContext(gldc); if (!tmp || !wglMakeCurrent(gldc, tmp)) return 0;
    PFNWGLCREATECONTEXTATTRIBS mk = (PFNWGLCREATECONTEXTATTRIBS)wglGetProcAddress("wglCreateContextAttribsARB");
    if (!mk) { fprintf(stderr, "[gl] wglCreateContextAttribsARB missing\n"); return 0; }
    static const int vers[][2] = { {4, 5}, {4, 3}, {3, 3} };
    for (int i = 0; i < 3 && !glrc; i++) {
        int at[] = { 0x2091, vers[i][0], 0x2092, vers[i][1], 0x9126, 1, 0 };   /* MAJOR, MINOR, PROFILE_MASK = core */
        glrc = mk(gldc, 0, at);
    }
    wglMakeCurrent(0, 0); wglDeleteContext(tmp);
    if (!glrc || !wglMakeCurrent(gldc, glrc)) return 0;
    gllib = GetModuleHandleA("opengl32.dll");
    PFNWGLSWAPINTERVAL si = (PFNWGLSWAPINTERVAL)wglGetProcAddress("wglSwapIntervalEXT");
    /* DDRX_VSYNC=1: wait for the screen's refresh when showing a frame (smoother scrolling
     * on some screens; the game still keeps its own time). Default: off, as before. */
    { const char *e = getenv("DDRX_VSYNC"); int vs = e ? e[0] == '1' : opt_vsync;   /* no switch: the options menu's saved value */
      opt_vsync = vs; swap_interval = si;
      if (si) si(vs ? 1 : 0); if (vs) fprintf(stderr, "[gl] vsync on\n"); }
    return 1;
}
/* look up an OpenGL function: newer ones from the driver, the old basic ones from opengl32.dll */
void *plat_gl_proc(const char *name) {
    void *p = (void *)wglGetProcAddress(name);
    if (p == 0 || p == (void *)1 || p == (void *)2 || p == (void *)3 || p == (void *)-1) p = gllib ? (void *)GetProcAddress(gllib, name) : 0;
    return p;
}
/* GPU renderer: the window's size to draw into (0 if there is no window / context) */
int plat_gl_begin_present(int *w, int *h) {
    if (!hwnd || !glrc) return 0;
    RECT cr; GetClientRect(hwnd, &cr); *w = cr.right; *h = cr.bottom;
    return *w > 0 && *h > 0;
}
/* GPU renderer: show the frame, then handle window messages and the title's FPS */
void plat_gl_end_present(void) { double t = raw_time(); SwapBuffers(gldc); lag_frame_shown(t, raw_time()); pump(); fps_title(); }

/* ---------------------------------------------------------------- XInput (loaded at run time) */
typedef struct { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } XPAD;
typedef struct { DWORD dwPacketNumber; XPAD Gamepad; } XSTATE;
typedef DWORD (WINAPI *XGetState)(DWORD, XSTATE *);
static XGetState xget; static int xtried;
/* Xbox-style controllers (XInput, loaded at run time so the game also starts without it): d-pad and buttons as PS2 buttons, pad 1 = player 1, pad 2 = player 2 */
static uint16_t xinput_buttons(int port) {
    if (!xtried) {
        xtried = 1;
        HMODULE m = LoadLibraryA("xinput1_4.dll"); if (!m) m = LoadLibraryA("xinput9_1_0.dll"); if (!m) m = LoadLibraryA("xinput1_3.dll");
        if (m) xget = (XGetState)GetProcAddress(m, "XInputGetState");
    }
    XSTATE s; if (!xget || xget(port, &s) != 0) return 0;
    WORD b = s.Gamepad.wButtons; uint16_t o = 0;
    if (b & 0x0001) o |= 0x0010; if (b & 0x0002) o |= 0x0040; if (b & 0x0004) o |= 0x0080; if (b & 0x0008) o |= 0x0020;  /* d-pad */
    if (b & 0x0010) o |= 0x0008; if (b & 0x0020) o |= 0x0001;                                                       /* start, back */
    if (b & 0x0100) o |= 0x0400; if (b & 0x0200) o |= 0x0800;                                                       /* LB RB */
    if (b & 0x1000) o |= 0x4000; if (b & 0x2000) o |= 0x2000; if (b & 0x4000) o |= 0x8000; if (b & 0x8000) o |= 0x1000; /* A B X Y */
    if (s.Gamepad.bLeftTrigger > 64) o |= 0x0100; if (s.Gamepad.bRightTrigger > 64) o |= 0x0200;
    return o;
}
/* ---------------------------------------------------------------- other pads: dance mats, PS2-to-USB
 * adapters and other joysticks that are not XInput, through winmm's joystick API.
 * First joystick -> player 1, second -> player 2. POV hat and the X/Y stick -> d-pad.
 * Buttons: a default map for common PS2 USB adapters (ASSUMED, not checked on real
 * hardware: 1 Triangle 2 Circle 3 Cross 4 Square 5 L2 6 R2 7 L1 8 R1 9 Select 10 Start
 * 13 Up 14 Right 15 Down 16 Left). Change it with controls.ini next to the program:
 *     button13=UP        (names: UP DOWN LEFT RIGHT START SELECT CROSS CIRCLE SQUARE
 *     button3=CROSS       TRIANGLE L1 R1 L2 R2, or NONE)
 * Start with DDRX_PADTEST=1 to have every button press written to log.txt with its number. */
static const struct { const char *n; uint16_t m; } padnames[] = {
    {"UP",0x0010},{"RIGHT",0x0020},{"DOWN",0x0040},{"LEFT",0x0080},{"START",0x0008},{"SELECT",0x0001},
    {"CROSS",0x4000},{"CIRCLE",0x2000},{"SQUARE",0x8000},{"TRIANGLE",0x1000},{"L1",0x0400},{"R1",0x0800},
    {"L2",0x0100},{"R2",0x0200},{"NONE",0} };
static const uint16_t joymap_default[32] = { 0x1000,0x2000,0x4000,0x8000, 0x0100,0x0200,0x0400,0x0800, 0x0001,0x0008, 0,0, 0x0010,0x0020,0x0040,0x0080 };
static uint16_t joymap[32] = { 0x1000,0x2000,0x4000,0x8000, 0x0100,0x0200,0x0400,0x0800, 0x0001,0x0008, 0,0, 0x0010,0x0020,0x0040,0x0080 };
static volatile int joyids[2] = { -1, -1 };         /* the joystick number each player uses (-1 none); set by joy_scan */
/* controls.ini, next to run.bat. One setting per line:
 *   button13=UP          a joystick / dance mat button (numbers from DDRX_PADTEST=1)
 *   key_F=LEFT           a keyboard key for player 1 (for mats that act as a keyboard)
 *   key2_NUMPAD4=LEFT    a keyboard key for player 2
 * Key names: A-Z, 0-9, F1-F12, NUMPAD0-NUMPAD9, UP DOWN LEFT RIGHT ENTER SPACE BACKSPACE
 * TAB ESC SHIFT CTRL, or CODEnn with the code DDRX_PADTEST prints. Button names: UP DOWN
 * LEFT RIGHT START SELECT CROSS CIRCLE SQUARE TRIANGLE L1 R1 L2 R2 NONE. */
static int vk_from_name(const char *n) {
    static const struct { const char *n; int vk; } t[] = {
        {"UP",VK_UP},{"DOWN",VK_DOWN},{"LEFT",VK_LEFT},{"RIGHT",VK_RIGHT},{"ENTER",VK_RETURN},{"SPACE",VK_SPACE},
        {"BACKSPACE",VK_BACK},{"TAB",VK_TAB},{"ESC",VK_ESCAPE},{"SHIFT",VK_SHIFT},{"CTRL",VK_CONTROL} };
    for (int i = 0; i < (int)(sizeof t / sizeof t[0]); i++) if (!_stricmp(n, t[i].n)) return t[i].vk;
    if (!_strnicmp(n, "NUMPAD", 6) && n[6] >= '0' && n[6] <= '9' && !n[7]) return VK_NUMPAD0 + n[6] - '0';
    if ((n[0] == 'F' || n[0] == 'f') && n[1] >= '1' && n[1] <= '9') { int k = atoi(n + 1); if (k >= 1 && k <= 12) return VK_F1 + k - 1; }
    if (!_strnicmp(n, "CODE", 4)) { int k = atoi(n + 4); if (k > 0 && k < 256) return k; }
    if (n[0] && !n[1]) { char c = (char)toupper((unsigned char)n[0]); if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return c; }
    return -1;
}
/* a PS2 button name from controls.ini / the settings file ("CROSS", "UP", ...) to its pad bit */
static uint16_t button_from_name(const char *n, int *ok) {
    for (int i = 0; i < (int)(sizeof padnames / sizeof padnames[0]); i++) if (!_stricmp(n, padnames[i].n)) { *ok = 1; return padnames[i].m; }
    *ok = 0; return 0;
}
/* once: default keys, then controls.ini if the player made one, then the Tab menu's saved keys and buttons on top */
static void load_controls(void) {
    static int done; if (done) return; done = 1;
    default_keys();
    FILE *f = fopen("controls.ini", "r");
    if (!f) { load_settings(1); return; }
    char line[128];
    while (fgets(line, sizeof line, f)) {
        int b, ok; char key[32], name[32];
        if (sscanf(line, " button%d = %31[A-Za-z0-9]", &b, name) == 2 && b >= 1 && b <= 32) {
            uint16_t m = button_from_name(name, &ok);
            if (ok) { joymap[b - 1] = m; fprintf(stderr, "[pad] controls.ini: button%d = %s\n", b, name); }
        } else if (sscanf(line, " key2_%31[A-Za-z0-9] = %31[A-Za-z0-9]", key, name) == 2 || sscanf(line, " key_%31[A-Za-z0-9] = %31[A-Za-z0-9]", key, name) == 2) {
            int p = strstr(line, "key2_") ? 1 : 0, vk = vk_from_name(key);
            uint16_t m = button_from_name(name, &ok);
            if (vk > 0 && ok) { keymap[p][vk] = m; if (p == 0 && keymap[1][vk]) keymap[1][vk] = 0; if (p == 1) keymap[0][vk] = 0;
                fprintf(stderr, "[pad] controls.ini: player %d key %s = %s\n", p + 1, key, name); }
            else fprintf(stderr, "[pad] controls.ini: can't read \"%s\"\n", key);
        }
    }
    fclose(f);
    load_settings(1);                                     /* controls changed in the options menu come last */
}

/* ---- finding joysticks / dance mats (winmm joystick API), again every 3 s so a mat plugged
 * in later works. Changed after a code review:
 *  - The looking is done on a thread of its own (joy_scan_thread), not the game's: asking
 *    Windows about up to 16 joystick numbers can take a while, and the game used to wait for
 *    it every 3 s. Each scan is timed; one over 5 ms is logged ("[pad] scan took").
 *  - Each mat keeps its side: a player whose mat is still there keeps it, and only an empty
 *    side takes a newly found one (in order). Before, every scan gave the first mat found to
 *    player 1 - so in Versus, if player 1's mat dropped out, player 2's steps went to player 1.
 *  - A side whose device changes starts its stick-axis check again (axes_ok).
 *  - Only real changes are logged (before: every mat was logged again on every scan).
 * The game reads the result (joyids) as it is; the scan thread writes a side only when it
 * changes. joy_setup is what the game calls: it starts the thread the first time. */
static volatile int joy_scan_req;                      /* a read failed: look again now (joy_buttons) */
static volatile int axes_ok[2];                         /* a stick's axes count only once it has been seen centred (also read by the precise-timing thread) */
/* is joystick number i there, and not an Xbox pad (XInput has those)? Fills its name. */
static int joy_usable(UINT i, char *name, size_t n) {
    JOYINFOEX ji; memset(&ji, 0, sizeof ji); ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
    if (joyGetPosEx(i, &ji) != JOYERR_NOERROR) return 0;
    JOYCAPSA caps; memset(&caps, 0, sizeof caps);
    if (joyGetDevCapsA(i, &caps, sizeof caps) == JOYERR_NOERROR && caps.wMid == 0x045E) return 0;   /* Microsoft = Xbox pad */
    snprintf(name, n, "%s", caps.szPname);
    return 1;
}
/* one scan: keep each side's mat if it is still there, give empty sides newly found ones */
static void joy_scan(void) {
    double t0 = raw_time();
    UINT num = joyGetNumDevs(); if (num > 16) num = 16;
    int seen[16] = {0}; char names[16][32];
    for (UINT i = 0; i < num; i++) seen[i] = joy_usable(i, names[i], sizeof names[i]);
    int ids[2] = { joyids[0], joyids[1] };
    for (int p = 0; p < 2; p++)                          /* a side whose mat has gone: empty */
        if (ids[p] >= 0 && (ids[p] >= (int)num || !seen[ids[p]])) { fprintf(stderr, "[pad] player %d's joystick / mat (%d) is gone\n", p + 1, ids[p]); ids[p] = -1; }
    for (int p = 0; p < 2; p++) if (ids[p] < 0)          /* an empty side: the first mat no side has */
        for (UINT i = 0; i < num; i++) if (seen[i] && ids[0] != (int)i && ids[1] != (int)i) {
            ids[p] = (int)i; fprintf(stderr, "[pad] player %d: joystick %u (%s)\n", p + 1, i, names[i]); break; }
    for (int p = 0; p < 2; p++) if (ids[p] != joyids[p]) { axes_ok[p] = 0; joyids[p] = ids[p]; }   /* (another device: check its axes again) */
    double d = raw_time() - t0; static int nslow;
    if (d > 0.005 && nslow++ < 50) fprintf(stderr, "[pad] scan took %.0f ms (on its own thread: the game didn't wait)\n", d * 1000);
}
/* the scan thread: a scan every 3 s, or at once when a read failed */
static DWORD WINAPI joy_scan_thread(LPVOID unused) {
    (void)unused;
    for (;;) { joy_scan(); for (int k = 0; k < 300 && !joy_scan_req; k++) Sleep(10); joy_scan_req = 0; }
    return 0;
}
/* called by the game's pad reads: start the scan thread the first time (the first scan is done here, so pads work from the first read) */
static void joy_setup(void) {
    static int started;
    load_controls();
    if (started) return;
    started = 1;
    joy_scan();
    HANDLE h = CreateThread(0, 0, joy_scan_thread, 0, 0, 0); if (h) { SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(h); }
}
/* a joystick's / dance mat's held buttons as PS2 buttons, through the button map */
static uint16_t joy_buttons(int port) {
    joy_setup();
    if (port < 0 || port > 1 || joyids[port] < 0) return 0;
    JOYINFOEX ji; memset(&ji, 0, sizeof ji); ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
    if (joyGetPosEx((UINT)joyids[port], &ji) != JOYERR_NOERROR) { joy_scan_req = 1; return 0; }   /* (gone? the scan thread looks at once) */
    uint16_t o = 0;
    for (int b = 0; b < 32; b++) if (ji.dwButtons & (1u << b)) o |= joymap[b];
    static DWORD lastb[2]; static int test = -1; if (test < 0) test = getenv("DDRX_PADTEST") != 0;
    if (test && ji.dwButtons != lastb[port]) {
        for (int b = 0; b < 32; b++) if ((ji.dwButtons & ~lastb[port]) & (1u << b)) fprintf(stderr, "[pad] player %d pressed button%d\n", port + 1, b + 1);
        lastb[port] = ji.dwButtons;
    }
    if (ji.dwPOV != 0xFFFF && ji.dwPOV <= 36000) {                       /* hat, in 1/100 degrees */
        DWORD a = ji.dwPOV;
        if (a >= 31500 || a <= 4500) o |= 0x0010;
        if (a >= 4500 && a <= 13500) o |= 0x0020;
        if (a >= 13500 && a <= 22500) o |= 0x0040;
        if (a >= 22500 && a <= 31500) o |= 0x0080;
    }
    if (ji.dwXpos >= 16384 && ji.dwXpos <= 49151 && ji.dwYpos >= 16384 && ji.dwYpos <= 49151) axes_ok[port] = 1;
    if (axes_ok[port]) {
        if (ji.dwXpos < 16384) o |= 0x0080; else if (ji.dwXpos > 49151) o |= 0x0020;   /* stick: 0..65535 */
        if (ji.dwYpos < 16384) o |= 0x0010; else if (ji.dwYpos > 49151) o |= 0x0040;
    }
    return o;
}
/* ---- precise step timing (Tab menu; rt.c rt_read_judgenow says how the game uses it).
 * A thread of its own looks at the arrows about 1000 times a second - the keys mapped to
 * them (GetAsyncKeyState), the Xbox-style pad's d-pad and the joystick / mat's buttons, hat
 * and stick, the same maps as below - and notes the moment each arrow went down. It only
 * notes times; what the game sees is still what plat_buttons gives it. When plat_buttons
 * then hands the game a new arrow press, the time since that arrow really went down is
 * passed on (the newest one if several arrows are new; 0 if the thread hadn't seen it). */
extern int rt_opt_precise; extern double rt_press_age[2]; extern unsigned long long rt_press_vb[2]; extern double rt_press_at[2], rt_read_at[2], rt_press_read[2];
static volatile double arrow_down_at[2][4];             /* per pad, per arrow (up, right, down, left): when it went down */
static unsigned fast_arrows(int port) {                 /* the arrows held right now, from every input this player has */
    unsigned o = 0;
    for (int k = 1; k < 256; k++) if ((keymap[port][k] & 0xF0) && (GetAsyncKeyState(k) & 0x8000)) o |= keymap[port][k] & 0xF0;
    if (xget) { XSTATE x; if (xget(port, &x) == 0) { WORD b = x.Gamepad.wButtons;
        if (b & 0x0001) o |= 0x0010; if (b & 0x0002) o |= 0x0040; if (b & 0x0004) o |= 0x0080; if (b & 0x0008) o |= 0x0020; } }
    int id = joyids[port];
    if (id >= 0) { JOYINFOEX ji; memset(&ji, 0, sizeof ji); ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
        if (joyGetPosEx((UINT)id, &ji) == JOYERR_NOERROR) {
            for (int b = 0; b < 32; b++) if (ji.dwButtons & (1u << b)) o |= joymap[b] & 0xF0;
            if (ji.dwPOV != 0xFFFF && ji.dwPOV <= 36000) { DWORD a = ji.dwPOV;
                if (a >= 31500 || a <= 4500) o |= 0x0010; if (a >= 4500 && a <= 13500) o |= 0x0020;
                if (a >= 13500 && a <= 22500) o |= 0x0040; if (a >= 22500 && a <= 31500) o |= 0x0080; }
            if (axes_ok[port]) { if (ji.dwXpos < 16384) o |= 0x0080; else if (ji.dwXpos > 49151) o |= 0x0020;
                                 if (ji.dwYpos < 16384) o |= 0x0010; else if (ji.dwYpos > 49151) o |= 0x0040; } } }
    return o;
}
/* precise step timing: a thread that looks at the arrows every millisecond and notes when each went down */
static DWORD WINAPI fast_input_thread(LPVOID unused) {
    (void)unused; unsigned prev[2] = { 0, 0 };
    timeBeginPeriod(1); SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    for (;;) {
        if (!rt_opt_precise) { prev[0] = prev[1] = 0; Sleep(50); continue; }
        for (int port = 0; port < 2; port++) {
            unsigned b = fast_arrows(port), nw = b & ~prev[port]; prev[port] = b;
            if (nw) { double t = raw_time(); for (int k = 0; k < 4; k++) if (nw & (0x10u << k)) arrow_down_at[port][k] = t; }
        }
        Sleep(1);
    }
    return 0;
}
static void precise_read(int port, uint16_t b) {          /* plat_buttons: the game is reading this pad now */
    static uint16_t prev[2]; static int started;
    if (!started && rt_opt_precise) { started = 1; xinput_buttons(port); HANDLE h = CreateThread(0, 0, fast_input_thread, 0, 0, 0); if (h) CloseHandle(h); }
    unsigned nw = b & ~prev[port & 1] & 0xF0; prev[port & 1] = b;
    if (!rt_opt_precise) return;
    double t = raw_time(), age = -1;
    rt_read_at[port & 1] = t;                             /* (every read: the judge measures from the latest one) */
    if (!nw) return;
    for (int k = 0; k < 4; k++) if (nw & (0x10u << k)) {
        double a = t - arrow_down_at[port & 1][k];
        if (!(a >= 0 && a < 0.034)) a = 0;               /* not seen by the thread (yet): no correction */
        if (age < 0 || a < age) age = a;
    }
    extern unsigned long long rt_vblank_count;
    rt_press_age[port & 1] = age < 0 ? 0 : age; rt_press_vb[port & 1] = rt_vblank_count;
    rt_press_at[port & 1] = t - rt_press_age[port & 1];    /* when it really went down (not seen by the thread: the read itself, no correction) */
    rt_press_read[port & 1] = t;
    if (age > 0) { precise_sum += age; precise_n++; }
}
/* the runtime asks: which PS2 buttons does this player hold right now (keyboard + controller + mat) */
uint16_t plat_buttons(int port) { load_controls(); pump();
    uint16_t b = (uint16_t)(keys[port & 1] | xinput_buttons(port) | joy_buttons(port));
    precise_read(port, b);
    {   /* lag checker: when the game reads the pads, and a new arrow press in what it read */
        static uint16_t prev[2]; double t = raw_time();
        if (port == 0) { if (rd_last && t - rd_last < 0.5) { double g = t - rd_last; rd_sum += g; rd_n++; if (g > rd_max) rd_max = g; } rd_last = t; }
        if ((b & ~prev[port & 1] & 0xF0) && !lag_press) lag_press = t;   /* 0xF0 = up / right / down / left */
        prev[port & 1] = b;
    }
    rt_lights_buttons(port, b);                          /* pad lights follow the arrows that are held */
    return b; }

/* ---------------------------------------------------------------- audio (waveOut ring of buffers) */
#define NBUF 32
#define BUFFRAMES 256                                     /* 5.3 ms each at 48 kHz */
/* Sound queued ahead of the speakers. More = safer from crackles, but the music lags the
 * picture by that much, which a rhythm game feels. DDRX_AUDIOMS sets it (default 25 ms;
 * it was ~50-80 ms, which made songs feel slightly off the beat). */
static int PRIME = 5;
int plat_audio_target(void) { return PRIME * BUFFRAMES; }   /* spu2.c keeps the queue near this */
static HWAVEOUT wo; static WAVEHDR hdr[NBUF]; static int16_t abuf[NBUF][BUFFRAMES * 2]; static int afill, acur, paused;
/* Handing sound to the sound card (changed after a code review):
 *  - The buffers' headers are prepared once, when the sound card is opened, and reused (a
 *    returned buffer stays prepared). Before, every 5.3 ms buffer was unprepared, prepared
 *    again and written: three driver calls instead of one.
 *  - Every waveOutWrite result is checked. A buffer the driver refused is given back to the
 *    ring at once (that 5.3 ms of sound is lost, and logged). Before, a refused buffer never
 *    came back marked "done", so when the ring came round to it again all sound stopped for
 *    good.
 *  - The driver calls are made on a sound thread of their own, not the game's: the game
 *    only fills buffers and marks them ready (ready[]). On the player's laptop one
 *    waveOutWrite took 114-126 ms once a session, and the game's picture waited for it
 *    (log.txt: "frame took 118 ms: ... sound 116"). The thread also does the "ran out ->
 *    pause and refill" handling. DDRX_AUDIOTHREAD=0: calls made on the game's thread as
 *    before (still prepared once, still checked).
 *  - Pause and restart results are checked too (second code review): `paused` only changes
 *    when the driver accepted the call; a refused one is logged and tried again with a
 *    growing wait (10 ms .. 500 ms). Sound thrown away because every buffer was busy is
 *    counted and shown, with refused buffers and gaps, in a "[speed] sound lost" line.
 * NOT YET RUN on Windows: written from the waveOut documentation. */
static volatile LONG ready[NBUF];                        /* filled by the game, not yet handed to the driver */
static CRITICAL_SECTION wo_cs;                           /* one driver call at a time (sound thread, game thread, Tab menu) */
static HANDLE wo_ev;                                     /* wakes the sound thread: a buffer is ready */
static int wo_thread_on, wo_next;                        /* the sound thread is running; the next buffer for it to hand over */
static void wo_pump(void);
/* Sound lost, counted for the [speed] lines (plat_audio_losses): frames the game handed over
 * while every buffer was still busy (thrown away in plat_audio_push), frames in buffers the
 * driver refused, and how many times the card ran out (a gap). */
static volatile LONG lost_full, lost_refused, ran_out;
/* A pause or restart the driver refused: tried again after 10 ms, then 20, 40 ... at most
 * 500 ms apart (never a busy loop). `paused` is only changed when the call went through, so
 * it always says what the sound card is really doing. */
static double wo_retry_at; static int wo_retry_ms;
static int wo_played;                                    /* the sound has started at least once (before that, an empty queue isn't a gap) */
/* a driver call (waveOutPause / waveOutRestart) was refused: log it and wait before the next try */
static void wo_refused(const char *what, MMRESULT r) {
    wo_retry_ms = wo_retry_ms ? (wo_retry_ms * 2 > 500 ? 500 : wo_retry_ms * 2) : 10;
    wo_retry_at = plat_time() + wo_retry_ms / 1000.0;
    static int n; if (n++ < 50) fprintf(stderr, "[audio] the sound card refused %s (error %u) at %.1f s - trying again in %d ms\n", what, (unsigned)r, plat_time(), wo_retry_ms);
}
/* the call went through: no waiting before the next one */
static void wo_accepted(void) { wo_retry_ms = 0; wo_retry_at = 0; }
/* the sound thread: hands ready buffers to the driver, and checks for running out every 5 ms */
static DWORD WINAPI wo_thread(LPVOID unused) {
    (void)unused;
    for (;;) { WaitForSingleObject(wo_ev, 5); EnterCriticalSection(&wo_cs); wo_pump(); LeaveCriticalSection(&wo_cs); }
    return 0;
}
/* open the sound card (waveOut): 16-bit stereo at the given rate, a ring of small buffers */
void plat_audio_init(int rate) {
    WAVEFORMATEX f; memset(&f, 0, sizeof f);
    f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = 2; f.nSamplesPerSec = rate; f.wBitsPerSample = 16;
    f.nBlockAlign = 4; f.nAvgBytesPerSec = rate * 4;
    if (waveOutOpen(&wo, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) { wo = 0; return; }
    for (int i = 0; i < NBUF; i++) {                     /* prepared once, here (see above) */
        hdr[i].lpData = (LPSTR)abuf[i]; hdr[i].dwBufferLength = BUFFRAMES * 4; hdr[i].dwFlags = 0;
        if (waveOutPrepareHeader(wo, &hdr[i], sizeof hdr[i]) != MMSYSERR_NOERROR) { fprintf(stderr, "[audio] the sound card refused its buffers - no sound\n"); waveOutClose(wo); wo = 0; return; }
        hdr[i].dwFlags |= WHDR_DONE;                     /* free to fill */
    }
    { const char *e = getenv("DDRX_AUDIOMS"); int ms = e ? atoi(e) : opt_audioms; if (ms < 8) ms = 8; if (ms > 150) ms = 150;   /* no switch: the options menu's saved value (25 unless changed) */
      opt_audioms = ms;
      PRIME = (ms * 48 + BUFFRAMES - 1) / BUFFRAMES; if (PRIME > NBUF - 4) PRIME = NBUF - 4;
      fprintf(stderr, "[audio] %d ms of sound queued (DDRX_AUDIOMS)\n", PRIME * BUFFRAMES / 48); }
    { MMRESULT r = waveOutPause(wo);                     /* start once PRIME buffers are waiting */
      if (r == MMSYSERR_NOERROR) paused = 1;
      else { paused = 0; wo_refused("to pause before the sound starts", r); } }   /* refused: it really is playing; wo_pump pauses it (tried again, 10-500 ms apart) while nothing is queued */
    InitializeCriticalSection(&wo_cs);
    { const char *e = getenv("DDRX_AUDIOTHREAD");
      if (!(e && *e == '0') && (wo_ev = CreateEvent(0, FALSE, FALSE, 0))) {
          HANDLE t = CreateThread(0, 0, wo_thread, 0, 0, 0);
          if (t) { SetThreadPriority(t, THREAD_PRIORITY_HIGHEST); CloseHandle(t); wo_thread_on = 1; } }
      fprintf(stderr, "[audio] sound handed to the card %s\n", wo_thread_on ? "on a sound thread of its own" : "on the game's thread"); }
}
/* Stall hunt: a sound-card call that takes over 4 ms holds the whole game up (log.txt had
 * frames with 90-100 ms spent in 'sound'). Each slow call is logged by name, at most 200. */
static void wo_slow(const char *what, double t0) {
    double d = plat_time() - t0; static int n;
    if (d > 0.004 && n++ < 200) fprintf(stderr, "[audio] slow sound-card call: %s took %.0f ms at %.1f s\n", what, d * 1000, plat_time());
}
#define WO_TIMED(what, call) do { double t0_ = plat_time(); call; wo_slow(what, t0_); } while (0)
/* how many buffers are waiting to be played: with the driver, or filled and not yet handed over */
/* has the driver finished with buffer i (or never had it)? (read fresh each time: the driver sets the flag from its own thread) */
static int hdr_done(int i) { return (((volatile WAVEHDR *)&hdr[i])->dwFlags & WHDR_DONE) != 0; }
static int audio_busy(void) { int n = 0; for (int i = 0; i < NBUF; i++) if (ready[i] || !hdr_done(i)) n++; return n; }
/* how many the driver itself holds */
static int audio_in_driver(void) { int n = 0; for (int i = 0; i < NBUF; i++) if (!hdr_done(i)) n++; return n; }
/* hand over the ready buffers in order, then: ran out -> pause; enough waiting again -> play (call with wo_cs held) */
static void wo_pump(void) {
    while (ready[wo_next]) {
        WAVEHDR *h = &hdr[wo_next]; MMRESULT r;
        WO_TIMED("waveOutWrite", r = waveOutWrite(wo, h, sizeof *h));
        if (r == WAVERR_UNPREPARED && waveOutPrepareHeader(wo, h, sizeof *h) == MMSYSERR_NOERROR) WO_TIMED("waveOutWrite", r = waveOutWrite(wo, h, sizeof *h));
        if (r != MMSYSERR_NOERROR) {                     /* refused: give the buffer back to the ring (its sound is lost) */
            h->dwFlags |= WHDR_DONE;
            InterlockedExchangeAdd(&lost_refused, BUFFRAMES);
            static int nf; if (nf++ < 50) fprintf(stderr, "[audio] the sound card refused a buffer (waveOutWrite error %u) - 5 ms of sound lost\n", (unsigned)r);
        }
        InterlockedExchange(&ready[wo_next], 0);
        wo_next = (wo_next + 1) % NBUF;
    }
    /* Crackle fix: if the sound card ran out of sound (the game was late), pause it and
     * refill PRIME buffers before playing again, so a short delay gives one clean gap
     * instead of a stream of tiny ones. */
    int held = audio_in_driver();
    if (paused == 2) return;                             /* (the Tab menu has the sound paused) */
    if (plat_time() < wo_retry_at) return;               /* (a refused pause/restart: waiting before trying again) */
    MMRESULT r;
    if (!paused && held > 0) wo_played = 1;              /* (playing with sound queued: from now on an empty queue is a gap) */
    if (!paused && held == 0) {
        static int seen; if (!seen && wo_played) { seen = 1; InterlockedIncrement(&ran_out);
            static int nu; if (nu++ < 200) fprintf(stderr, "[audio] sound ran out at %.1f s (the game was late; a short gap)\n", plat_time()); }
        WO_TIMED("waveOutPause", r = waveOutPause(wo));
        if (r == MMSYSERR_NOERROR) { paused = 1; seen = 0; wo_accepted(); } else wo_refused("to pause", r);
    }
    if (paused == 1 && held >= PRIME) {
        WO_TIMED("waveOutRestart", r = waveOutRestart(wo));
        if (r == MMSYSERR_NOERROR) { paused = 0; wo_played = 1; wo_accepted(); } else wo_refused("to play again", r);
    }
}
/* hand finished sound to the sound card (volume applied here) */
void plat_audio_push(const int16_t *s, int frames) {
    if (!wo) return;
    if (!wo_thread_on) { EnterCriticalSection(&wo_cs); wo_pump(); LeaveCriticalSection(&wo_cs); }   /* (no sound thread: here, as before) */
    while (frames > 0) {
        if (ready[acur] || !hdr_done(acur)) {            /* all buffers busy: the rest of this sound is thrown away (counted, and the first 50 times logged) */
            InterlockedExchangeAdd(&lost_full, frames);
            static int nd; if (nd++ < 50) fprintf(stderr, "[audio] sound thrown away at %.1f s: %.1f ms (every buffer still busy)\n", plat_time(), frames / 48.0);
            return;
        }
        int n = BUFFRAMES - afill; if (n > frames) n = frames;
        if (opt_volume >= 100) memcpy(abuf[acur] + afill * 2, s, (size_t)n * 4);
        else { int16_t *d = abuf[acur] + afill * 2; for (int k = 0; k < n * 2; k++) d[k] = (int16_t)((int)s[k] * opt_volume / 100); }   /* options menu: volume */
        afill += n; s += n * 2; frames -= n;
        if (afill == BUFFRAMES) {                        /* full: ready for the driver */
            InterlockedExchange(&ready[acur], 1);
            acur = (acur + 1) % NBUF; afill = 0;
            if (wo_thread_on) SetEvent(wo_ev);
            else { EnterCriticalSection(&wo_cs); wo_pump(); LeaveCriticalSection(&wo_cs); }
        }
    }
}
/* sound lost since the last call, in ms (thrown away: buffers all busy; refused by the driver), and the card's gaps; 0 if there is no sound card */
int plat_audio_losses(double *full_ms, double *refused_ms, int *gaps) {
    *full_ms = InterlockedExchange(&lost_full, 0) / 48.0; *refused_ms = InterlockedExchange(&lost_refused, 0) / 48.0; *gaps = InterlockedExchange(&ran_out, 0);
    return wo != 0;
}
int plat_audio_queued(void) {                            /* samples waiting to be played */
    if (!wo) return -1;
    return audio_busy() * BUFFRAMES + afill;
}

/* ---------------------------------------------------------------- PC options menu (Tab)
 * A small window on top of the game, drawn with plain GDI text. While it is open the game
 * is paused: menu_run() does not return to the game until the menu closes, the sound card
 * is paused, and the time spent here is taken out of plat_time().
 * Keys: Up/Down select, Left/Right change, Enter OK, Esc or Tab back / close. A controller
 * works too (d-pad, CROSS = OK, CIRCLE = back).
 * Settings are saved to ddrx_settings.ini when the menu closes (controls.ini is never
 * written; once controls have been saved here they are used instead of controls.ini). */
enum { MP_MAIN, MP_VIDEO, MP_AUDIO, MP_KEYS1, MP_KEYS2, MP_PAD, MP_AUTO, MP_LIGHTS, MP_PROFILES, MP_TIMING, MP_FIND };
enum { MI_WKEY0 = 70, MI_LAGINFO = 72,                  /* 72: the lag checker's line (nothing to change) */
                                         /* 70, 71: the next / previous song wheel keys */
       MI_RESUME = 1, MI_VIDEO, MI_AUDIO, MI_KEYS1, MI_KEYS2, MI_PAD, MI_FPS, MI_DEFAULTS, MI_QUIT, MI_FPSSCREEN, MI_UNLOCK, MI_AUTOPAGE, MI_AUTO, MI_EARLYLATE, MI_CENTER, MI_WHEEL, MI_GETSONGS, MI_PRECISE, MI_GHOST, MI_PROFILES = 85, MI_HZ120 = 86, MI_VIDSMOOTH = 87, MI_TIMING = 88, MI_OFFSET = 89, MI_TAPTEST = 90, MI_USEAVG = 91, MI_STATS = 92, MI_CAMTEST = 93, MI_FIND = 94, MI_FINDQ = 95, MI_FINDMORE = 96, MI_FINDPREV = 97, MI_FINDNEXT = 98, MI_CALSONG = 120, MI_FIND0 = 300, MI_PROF1 = 80, MI_PROF2, MI_PROFNEW,   /* (85: past MI_FULL = 20 and the others) */ MI_SHARE0 = 40, MI_LIGHTS = 50, MI_LIGHTSON, MI_LIGHTBOARD, MI_LIGHT0 = 60,
       MI_FULL = 20, MI_VSYNC, MI_SCALE, MI_VOLUME = 30, MI_REVERB, MI_LIMITER, MI_DELAY, MI_BACK = 99,
       MI_KEY0 = 100, MI_BTN0 = 200 };
typedef struct { char label[96]; char value[64]; int id; } MenuItem;   /* (UTF-8: Find a song shows titles as the song files have them) */
static MenuItem mitems[28]; static int mcount, mpage, msel, mcapture;   /* mcapture: item id waiting for a key / button press */
static HWND mwnd; static HFONT mfont, mfont_big; static DWORD mjoy_start[2]; static uint16_t mpad_prev;
static int keys_saved;                                  /* controls were changed in the menu (or loaded from ddrx_settings.ini) */

/* set how much sound is queued ahead (10-150 ms), as whole sound buffers */
static void set_audio_ms(int ms) {
    if (ms < 10) ms = 10; if (ms > 150) ms = 150;
    opt_audioms = ms; PRIME = (ms * 48 + BUFFRAMES - 1) / BUFFRAMES; if (PRIME > NBUF - 4) PRIME = NBUF - 4;
}
static int fps_screen_on(void) { if (rt_opt_fps_overlay >= 0) return rt_opt_fps_overlay; { const char *e = getenv("DDRX_SHOWFPS"); return !e || *e == '1'; } }   /* on unless DDRX_SHOWFPS=0 (asked for) */
static int reverb_on(void) { if (rt_opt_reverb >= 0) return rt_opt_reverb; { const char *e = getenv("DDRX_REVERB"); return !(e && *e == '0'); } }
/* the limiter / reverb / on-screen FPS options: the menu's value if set, else the DDRX_ switch, else the default */
static int limiter_on(void) { if (rt_opt_limiter >= 0) return rt_opt_limiter; { const char *e = getenv("DDRX_LIMITER"); return !(e && *e == '0'); } }

/* ---- ddrx_settings.ini: "name=number" lines, then the controls:
 *   clearkeys            forget controls.ini's and the built-in keyboard keys
 *   key P CODE BUTTON    player P (1/2), Windows key code, PS2 button name
 *   button N BUTTON      joystick / dance mat button N (1-32)
 * keys_part 0: the numbers (at start-up); 1: the controls (after controls.ini). */
static void load_settings(int keys_part) {
    FILE *f = fopen("ddrx_settings.ini", "r"); if (!f) return;
    char line[128], name[32], bname[32]; int v, p, k, ok;
    while (fgets(line, sizeof line, f)) {
        if (!keys_part) {
            if (!strncmp(line, "profile1=", 9) || !strncmp(line, "profile2=", 9)) {   /* each side's profile ("" = none) */
                int side = line[7] - '1', k = 0; char pn[24];
                for (const char *q = line + 9; *q && *q != '\r' && *q != '\n' && k < 23; q++) pn[k++] = *q; pn[k] = 0;
                snprintf(rt_profile[side], sizeof rt_profile[side], "%s", pn); continue; }
            if (!strncmp(line, "wheelname=", 10)) { char wn[64]; int k = 0; for (const char *q = line + 10; *q && *q != '\r' && *q != '\n' && k < 63; q++) wn[k++] = *q; wn[k] = 0; rt_wheel_boot_name(wn); continue; }   /* the song wheel to start on */
            if (sscanf(line, " %31[a-z0-9_] = %d", name, &v) != 2) continue;
            if (!strcmp(name, "fullscreen")) opt_fullscreen = v != 0;
            else if (!strcmp(name, "vsync")) opt_vsync = v != 0;
            else if (!strcmp(name, "scale")) { if (v >= 1 && v <= 4) opt_scale = v; }
            else if (!strcmp(name, "volume")) { if (v >= 0 && v <= 100) opt_volume = v; }
            else if (!strcmp(name, "audioms")) { if (v >= 10 && v <= 150) opt_audioms = v; }
            else if (!strcmp(name, "showfps")) opt_showfps = v != 0;
            else if (!strcmp(name, "reverb")) rt_opt_reverb = v != 0;
            else if (!strcmp(name, "limiter")) rt_opt_limiter = v != 0;
            else if (!strcmp(name, "fpsonscreen")) rt_opt_fps_overlay = v != 0;
            else if (!strcmp(name, "unlockall")) rt_opt_unlock_all = v < 0 ? 0 : v > 2 ? 2 : v;   /* 0 off, 1 songs, 2 everything (older settings files have 0/1) */
            else if (!strcmp(name, "autoplay")) rt_opt_autoplay = v != 0;
            else if (!strcmp(name, "center")) rt_opt_center = v != 0;
            else if (!strcmp(name, "precise")) rt_opt_precise = v != 0;
            else if (!strcmp(name, "offset")) { if (v >= -200 && v <= 200) rt_opt_offset_ms = v; }
            else if (!strcmp(name, "stats")) rt_opt_stats = v != 0;
            else if (!strcmp(name, "vidsmooth")) { extern int rt_opt_vidsmooth; rt_opt_vidsmooth = v != 0; }
            else if (!strcmp(name, "hz120")) { extern int rt_opt_hz120; rt_opt_hz120 = v != 0; }
            else if (!strcmp(name, "ghost")) rt_opt_ghost = v >= 0 && v <= 2 ? v : 0;
            else if (!strcmp(name, "lights")) rt_lights_on = v != 0;
            else if (!strcmp(name, "wheel_key_next")) { if (v >= 0 && v < 256) wheel_key[0] = v; }   /* Windows key code, 0 = none */
            else if (!strcmp(name, "wheel_key_prev")) { if (v >= 0 && v < 256) wheel_key[1] = v; }
            else if (!strncmp(name, "light_", 6)) { for (int i = 0; i < 8; i++) if (!strcmp(name + 6, light_names[i]) && v >= 0 && v <= 96) rt_light_pin[i] = v; }   /* board pin per arrow light, 0 = none */
            else if (!strcmp(name, "earlylate")) { if (v >= 0 && v <= 2) rt_opt_earlylate = v; }
            else if (!strncmp(name, "autoplay_", 9)) { static const char *g[5] = { "marvelous", "perfect", "great", "good", "miss" };
                for (int i = 0; i < 5; i++) if (!strcmp(name + 9, g[i]) && v >= 0 && v <= 100) rt_opt_ap_share[i] = v; }
        } else {
            if (!strncmp(line, "clearkeys", 9)) { memset(keymap, 0, sizeof keymap); keys_saved = 1; }
            else if (sscanf(line, " key %d %d %31[A-Za-z0-9]", &p, &k, bname) == 3) {
                uint16_t m = button_from_name(bname, &ok);
                if (ok && (p == 1 || p == 2) && k > 0 && k < 256) keymap[p - 1][k] = m;
            } else if (sscanf(line, " button %d %31[A-Za-z0-9]", &k, bname) == 2) {
                uint16_t m = button_from_name(bname, &ok);
                if (ok && k >= 1 && k <= 32) { joymap[k - 1] = m; keys_saved = 1; }
            }
        }
    }
    fclose(f);
    if (!keys_part) {
        /* the GPU renderer reads its scale from DDRX_SCALE (gs_gl.h): hand it the saved value
         * unless the switch was given */
        if (!getenv("DDRX_SCALE")) { char b[8]; snprintf(b, sizeof b, "%d", opt_scale); _putenv_s("DDRX_SCALE", b); }
        else { int sc = atoi(getenv("DDRX_SCALE")); if (sc >= 1 && sc <= 4) opt_scale = sc; }
    }
}
/* a pad bit back to its name, for saving */
static const char *button_name(uint16_t m) {
    for (int i = 0; i < 14; i++) if (padnames[i].m == m) return padnames[i].n;
    return "NONE";
}
/* write every option to ddrx_settings.ini (controls.ini is never written) */
static void save_settings(void) {
    FILE *f = fopen("ddrx_settings.ini", "w"); if (!f) return;
    fprintf(f, "# DDR X recomp - PC options, written by the Tab menu. Delete this file to go back to the defaults.\n");
    fprintf(f, "fullscreen=%d\nvsync=%d\nscale=%d\nvolume=%d\naudioms=%d\nshowfps=%d\nreverb=%d\nlimiter=%d\nfpsonscreen=%d\nunlockall=%d\n",
            fullscreen, opt_vsync, opt_scale, opt_volume, opt_audioms, opt_showfps, reverb_on(), limiter_on(), fps_screen_on(), rt_opt_unlock_all);
    fprintf(f, "earlylate=%d\ncenter=%d\nprecise=%d\nghost=%d\n", rt_opt_earlylate, rt_opt_center, rt_opt_precise, rt_opt_ghost);
    { extern int rt_opt_hz120, rt_opt_vidsmooth; fprintf(f, "hz120=%d\nvidsmooth=%d\n", rt_opt_hz120, rt_opt_vidsmooth); }
    fprintf(f, "offset=%d\nstats=%d\n", rt_opt_offset_ms, rt_opt_stats);
    fprintf(f, "lights=%d\n", rt_lights_on);
    fprintf(f, "wheel_key_next=%d\nwheel_key_prev=%d\n", wheel_key[0], wheel_key[1]);   /* song wheel keys (Windows key codes; F2 = 113, F3 = 114; 0 = none) */
    for (int i = 0; i < 8; i++) fprintf(f, "light_%s=%d\n", light_names[i], rt_light_pin[i]);   /* pin on the light board, 0 = none */
    fprintf(f, "wheelname=%s\n", rt_wheel_pending() >= 0 ? rt_wheel_pending_name() : rt_wheel_name());
    fprintf(f, "profile1=%s\nprofile2=%s\n", rt_profile[0], rt_profile[1]);
    fprintf(f, "autoplay=%d\nautoplay_marvelous=%d\nautoplay_perfect=%d\nautoplay_great=%d\nautoplay_good=%d\nautoplay_miss=%d\n", rt_cal_autoplay_setting(),   /* (not the phone test's) */
            rt_opt_ap_share[0], rt_opt_ap_share[1], rt_opt_ap_share[2], rt_opt_ap_share[3], rt_opt_ap_share[4]);
    if (keys_saved) {
        fprintf(f, "clearkeys\n");
        for (int p = 0; p < 2; p++) for (int k = 1; k < 256; k++) if (keymap[p][k]) fprintf(f, "key %d %d %s\n", p + 1, k, button_name(keymap[p][k]));
        for (int b = 0; b < 32; b++) fprintf(f, "button %d %s\n", b + 1, button_name(joymap[b]));
    }
    fclose(f);
}

/* ---- names shown in the menu */
static void vk_name(int vk, char *out, int n) {
    static const struct { int vk; const char *n; } t[] = {
        {VK_UP,"Up"},{VK_DOWN,"Down"},{VK_LEFT,"Left"},{VK_RIGHT,"Right"},{VK_RETURN,"Enter"},{VK_SPACE,"Space"},
        {VK_BACK,"Backspace"},{VK_TAB,"Tab"},{VK_SHIFT,"Shift"},{VK_CONTROL,"Ctrl"} };
    for (int i = 0; i < (int)(sizeof t / sizeof t[0]); i++) if (t[i].vk == vk) { snprintf(out, n, "%s", t[i].n); return; }
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) { snprintf(out, n, "%c", vk); return; }
    if (vk >= VK_F1 && vk <= VK_F12) { snprintf(out, n, "F%d", vk - VK_F1 + 1); return; }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { snprintf(out, n, "Numpad %d", vk - VK_NUMPAD0); return; }
    { char nm[32] = ""; GetKeyNameTextA((LONG)(MapVirtualKeyA((UINT)vk, 0) << 16), nm, sizeof nm);
      if (nm[0]) snprintf(out, n, "%s", nm); else snprintf(out, n, "key %d", vk); }
}
/* menu text: the keys / the mat buttons mapped to one PS2 button */
static void keys_for(int port, uint16_t mask, char *out, int n) {
    int len = 0; out[0] = 0;
    for (int k = 1; k < 256 && len < n - 20; k++) if (keymap[port][k] == mask) {
        char nm[32]; vk_name(k, nm, sizeof nm);
        len += snprintf(out + len, n - len, "%s%s", len ? ", " : "", nm);
    }
    if (!len) snprintf(out, n, "-");
}
/* same idea for controller buttons: "Button 3, Button 5" etc. for the menu */
static void buttons_for(uint16_t mask, char *out, int n) {
    int len = 0; out[0] = 0;
    for (int b = 0; b < 32 && len < n - 16; b++) if (joymap[b] == mask) len += snprintf(out + len, n - len, "%sbutton %d", len ? ", " : "", b + 1);
    if (!len) snprintf(out, n, "-");
}
/* add one line to the menu page being built */
static void madd(const char *label, const char *value, int id) {
    if (mcount >= (int)(sizeof mitems / sizeof mitems[0])) return;
    MenuItem *it = &mitems[mcount++];
    snprintf(it->label, sizeof it->label, "%s", label); snprintf(it->value, sizeof it->value, "%s", value); it->id = id;
}
/* fill the list of lines for the current menu page */
/* (Timing page: what menu_build shows of it; the page itself is explained further down) */
#define TAP_CLICKS 20
#define TAP_PERIOD 0.5                                   /* seconds between clicks */
#define TAP_LEAD 1.0                                     /* silence before the first click */
static HWAVEOUT tap_wo; static WAVEHDR tap_hdr; static int16_t *tap_buf;
static int tap_on, tap_n; static double tap_w0, tap_p0, tap_times[64];   /* tap_w0: when the sound was handed over; tap_p0: when its first sample was played, going by the sound card (1e300 = not known yet) */ static unsigned tap_prev; static char tap_msg[64];
static int cam_on; static char cam_msg[64];             /* camera test running (the page is explained further down) / its last message */
static int avg_used; static unsigned avg_serial;        /* the last song's average was added already (avg_serial: which song, rt.c rt_stats_serial) */
extern unsigned rt_stats_serial;
/* menu text is UTF-8 (plain ASCII for everything but Find a song's titles): drawn as Unicode,
 * so Japanese titles show (Windows takes the characters Segoe UI lacks from another font) */
static void text_u8(HDC dc, int x, int y, const char *s) {
    WCHAR w[128]; int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 128);
    if (n <= 0) { TextOutA(dc, x, y, s, (int)strlen(s)); return; }   /* (not valid UTF-8: as bytes) */
    TextOutW(dc, x, y, w, n - 1);
}
/* a UTF-8 title cut to about `cols` columns (a character past ASCII counts as 2, as kana and
 * kanji are about twice as wide), at a whole character, with "..." when cut */
static void utf8_cut(char *out, int size, const char *s, int cols) {
    const unsigned char *p = (const unsigned char *)s; int used = 0, k = 0;
    while (*p) {
        int len = *p >= 0xF0 ? 4 : *p >= 0xE0 ? 3 : *p >= 0xC0 ? 2 : 1, w = len > 1 ? 2 : 1;
        if (used + w > cols || k + len + 4 > size) { snprintf(out + k, (size_t)(size - k), "..."); return; }
        memcpy(out + k, p, (size_t)len); k += len; used += w; p += len;
    }
    out[k] = 0;
}
/* Find a song (wheels.c does the searching and the jump): the text typed so far and the songs
 * shown for it (their wheel, slot and title) */
#define FIND_MAX 18                                      /* songs on one page */
#define FIND_ALL (64 * 77)                               /* every song of every wheel (MAXWHEELS x 77): all matches can be paged through */
static char find_q[32]; static int find_w[FIND_ALL], find_s[FIND_ALL], find_page; static const char *find_t[FIND_ALL];
int rt_song_search(const char *q, int *wh, int *slot, const char **title, int max);
const char *rt_wheel_name_of(int w);
void rt_song_goto(int w, int slot);
/* fill the list of lines for the current menu page (mitems), from the settings as they are now */
static void menu_build(void) {
    char v[64]; mcount = 0;
    switch (mpage) {
    case MP_MAIN:
        madd("Resume game", "", MI_RESUME); madd("Video", ">", MI_VIDEO); madd("Audio", ">", MI_AUDIO);
        madd("Keyboard - player 1", ">", MI_KEYS1); madd("Keyboard - player 2", ">", MI_KEYS2);
        madd("Controller / dance mat buttons", ">", MI_PAD);
        madd("Centre arrows (1 player, single)", rt_opt_center ? "On  (from the next song)" : "Off", MI_CENTER);
        madd("EARLY / LATE on screen", rt_opt_earlylate == 0 ? "Off" : rt_opt_earlylate == 1 ? "On (not on MARVELOUS)" : "On (every judgment)", MI_EARLYLATE);
        snprintf(v, sizeof v, "offset %+d ms, precise %s  >", rt_opt_offset_ms, rt_opt_precise ? "on" : "off");
        madd("Timing (offset, tap test)", v, MI_TIMING);
        madd("Ghost (your best run)", rt_opt_ghost == 1 ? "P2 side  (you play P1, pick VERSUS)" : rt_opt_ghost == 2 ? "P1 side  (you play P2, pick VERSUS)" : "Off", MI_GHOST);
        snprintf(v, sizeof v, "P1: %s   P2: %s  >", rt_profile[0][0] ? rt_profile[0] : "none", rt_profile[1][0] ? rt_profile[1] : "none");
        madd("Profiles (scores and ghosts)", v, MI_PROFILES);
        { char k0[24] = "-", k1[24] = "-";
          if (wheel_key[0]) vk_name(wheel_key[0], k0, sizeof k0);
          if (wheel_key[1]) vk_name(wheel_key[1], k1, sizeof k1);
          snprintf(v, sizeof v, "%.40s  (%s / %s)", rt_wheel_pending() >= 0 ? rt_wheel_pending_name() : rt_wheel_name(), k0, k1); }
        madd(rt_wheel_count() > 1 ? "Song wheel" : "Song wheel (no packs in wheels\\)", v, MI_WHEEL);
        for (int i = 0; i < 2; i++) {                    /* the keys for it (Enter: press a new one) */
            char kn[24] = "none";
            if (wheel_key[i]) vk_name(wheel_key[i], kn, sizeof kn);
            if (wheel_key[i] && (keymap[0][wheel_key[i]] || keymap[1][wheel_key[i]])) snprintf(v, sizeof v, "%s  (also a game button - not used)", kn);
            else snprintf(v, sizeof v, "%s", kn);
            madd(i ? "   key: previous song wheel" : "   key: next song wheel", mcapture == MI_WKEY0 + i ? "press a key..." : v, MI_WKEY0 + i);
        }
        madd("Find a song", "type part of a title  >", MI_FIND);
        madd("Autoplay", rt_opt_autoplay ? "On  >" : "Off  >", MI_AUTOPAGE);
        madd("Pad lights (Ultimarc board)", ">", MI_LIGHTS);
        madd("Unlock", rt_opt_unlock_all == 2 ? "Everything  (your save is not changed)" : rt_opt_unlock_all ? "All songs  (your save is not changed)" : "Off", MI_UNLOCK);
        madd("Frame rate on screen (top left)", fps_screen_on() ? "On" : "Off", MI_FPSSCREEN);
        madd("Frame rate in the window title", opt_showfps ? "On" : "Off", MI_FPS);
        madd("Lag check (last 10 s)", lag_text, MI_LAGINFO);
        madd("Reset all controls to the defaults", "", MI_DEFAULTS); madd("Quit game", "", MI_QUIT);
        break;
    case MP_VIDEO:
        madd("Full screen", fullscreen ? "On" : "Off", MI_FULL);
        madd("VSync", swap_interval ? (opt_vsync ? "On" : "Off") : "not available", MI_VSYNC);
        { extern int rt_opt_vidsmooth; madd("Video smoothing", rt_opt_vidsmooth ? "On  (song and menu videos less blocky)" : "Off  (videos pixel for pixel)", MI_VIDSMOOTH); }
        { extern int rt_opt_hz120; madd("Arrows at 120 fps (120 Hz+ screens)", rt_opt_hz120 ? "On  (an in-between picture in songs)" : "Off", MI_HZ120); }
        snprintf(v, sizeof v, "%dx  (used from the next start)", opt_scale); madd("3D resolution", v, MI_SCALE);
        madd("Back", "", MI_BACK);
        break;
    case MP_AUDIO:
        snprintf(v, sizeof v, "%d%%", opt_volume); madd("Volume", v, MI_VOLUME);
        madd("Reverb (echo, as on the PS2)", reverb_on() ? "On" : "Off", MI_REVERB);
        madd("Limiter (stops loud parts clipping)", limiter_on() ? "On" : "Off", MI_LIMITER);
        snprintf(v, sizeof v, "%d ms", opt_audioms); madd("Sound delay (lower = tighter, may crackle)", v, MI_DELAY);
        madd("Back", "", MI_BACK);
        break;
    case MP_KEYS1: case MP_KEYS2:
        for (int i = 0; i < 14; i++) { keys_for(mpage == MP_KEYS2, padnames[i].m, v, sizeof v); madd(padnames[i].n, mcapture == MI_KEY0 + i ? "press a key..." : v, MI_KEY0 + i); }
        madd("Back", "", MI_BACK);
        break;
    case MP_AUTO: {
        static const char *gn[5] = { "MARVELOUS", "PERFECT", "GREAT", "GOOD", "MISS" };
        int sum = 0; for (int i = 0; i < 5; i++) sum += rt_opt_ap_share[i];
        madd("Autoplay", rt_opt_autoplay ? "On" : "Off", MI_AUTO);
        for (int i = 0; i < 5; i++) { snprintf(v, sizeof v, "%d%%", sum ? (rt_opt_ap_share[i] * 100 + sum / 2) / sum : (i == 0 ? 100 : 0)); madd(gn[i], v, MI_SHARE0 + i); }
        madd("All MARVELOUS", "", MI_SHARE0 + 9);
        madd("Back", "", MI_BACK);
        break; }
    case MP_LIGHTS: {
        static const char *ln[8] = { "Player 1 Left", "Player 1 Down", "Player 1 Up", "Player 1 Right", "Player 2 Left", "Player 2 Down", "Player 2 Up", "Player 2 Right" };
        madd("Lights", rt_lights_on ? "On" : "Off", MI_LIGHTSON);
        madd("Board (Enter: look again)", rt_lights_board(), MI_LIGHTBOARD);
        for (int i = 0; i < 8; i++) { if (rt_light_pin[i] > 0) snprintf(v, sizeof v, "pin %d", rt_light_pin[i]); else snprintf(v, sizeof v, "none"); madd(ln[i], v, MI_LIGHT0 + i); }
        madd("Back", "", MI_BACK);
        break; }
    case MP_PAD:
        for (int i = 0; i < 14; i++) { buttons_for(padnames[i].m, v, sizeof v); madd(padnames[i].n, mcapture == MI_BTN0 + i ? "press a button..." : v, MI_BTN0 + i); }
        madd("Back", "", MI_BACK);
        break;
    case MP_TIMING: {                                    /* timing offset, tap test, last song's average, breakdown, precise timing */
        if (rt_opt_offset_ms) snprintf(v, sizeof v, "%+d ms  (judged %d ms %s)", rt_opt_offset_ms, abs(rt_opt_offset_ms), rt_opt_offset_ms > 0 ? "earlier" : "later");
        else snprintf(v, sizeof v, "0 ms  (as the game judges)");
        madd("Timing offset", v, MI_OFFSET);
        if (tap_on) snprintf(v, sizeof v, "listening... %d taps", tap_n);
        else snprintf(v, sizeof v, "%s", tap_msg[0] ? tap_msg : "Enter: start (20 clicks)");
        madd("Tap test", v, MI_TAPTEST);
        { double a; int n = rt_stats_median(&a);
          if (avg_used && avg_serial != rt_stats_serial) avg_used = 0;   /* (another song has been played since) */
          if (n < 20) snprintf(v, sizeof v, "play a song first (20 steps or more)");
          else if (avg_used) snprintf(v, sizeof v, "added - play another song to go on");
          else snprintf(v, sizeof v, "%d ms %s over %d steps  (Enter: add)", (int)(fabs(a) + 0.5), a < 0 ? "early" : "late", n);
          madd("Use the last song's median", v, MI_USEAVG); }
        madd("Camera test (film the screen in slo-mo)", cam_on ? "running... Esc: stop" : cam_msg[0] ? cam_msg : "Enter: start", MI_CAMTEST);
        { int mk, st = rt_cal_status(&mk);              /* the phone test in a song (rt.c) */
          if (st == 1) snprintf(v, sizeof v, "armed - start a song, film it  (Enter: off)");
          else if (st == 2) snprintf(v, sizeof v, "running: %d of 16 marks", mk);
          else if (st == 3) snprintf(v, sizeof v, "done - give the video to calibrate.bat");
          else snprintf(v, sizeof v, "Enter: the next song (autoplay) flashes and clicks");
          madd("Phone test in a song", v, MI_CALSONG); }
        madd("Timing breakdown after songs", rt_opt_stats ? "On  (until you press on the results)" : "Off", MI_STATS);
        madd("Precise step timing", rt_opt_precise ? "On  (judged when you step)" : "Off  (as the PS2: once a frame)", MI_PRECISE);
        madd("Back", "", MI_BACK);
        break; }
    case MP_FIND: {                                      /* the search line, the songs that match, Back */
        snprintf(v, sizeof v, "%s_", find_q);
        madd("Search", v, MI_FINDQ);
        int n = find_q[0] ? rt_song_search(find_q, find_w, find_s, find_t, FIND_ALL) : 0;
        if (n > FIND_ALL) n = FIND_ALL;
        if (find_page * FIND_MAX >= n) find_page = 0;
        int start = find_page * FIND_MAX, pages = (n + FIND_MAX - 1) / FIND_MAX;
        if (find_page > 0) { snprintf(v, sizeof v, "page %d of %d", find_page + 1, pages); madd("< Previous page", v, MI_FINDPREV); }
        for (int i = start; i < n && i < start + FIND_MAX; i++) {
            char lb[96]; utf8_cut(lb, sizeof lb, find_t[i], 38);
            snprintf(v, sizeof v, "%.60s", find_w[i] ? rt_wheel_name_of(find_w[i]) : "DDR X (the game's own songs)");
            madd(lb, v, MI_FIND0 + (i - start));
        }
        if (n > start + FIND_MAX) { snprintf(v, sizeof v, "%d more (page %d of %d)", n - start - FIND_MAX, find_page + 1, pages); madd("Next page >", v, MI_FINDNEXT); }
        else if (find_q[0] && !n) madd("No song has that in its title", "", MI_FINDMORE);
        madd("Back", "", MI_BACK);
        break; }
    case MP_PROFILES:
        for (int i = 0; i < 2; i++) madd(i ? "Player 2 profile" : "Player 1 profile", rt_profile[i][0] ? rt_profile[i] : "none  (scores on the memory card)", MI_PROF1 + i);
        if (prof_entry) snprintf(v, sizeof v, "%s_", prof_typing); else snprintf(v, sizeof v, "Enter, then type a name");
        madd("New profile", v, MI_PROFNEW);
        madd("Back", "", MI_BACK);
        break;
    }
    if (msel >= mcount) msel = mcount - 1; if (msel < 0) msel = 0;
    /* on the Lights page the light under the cursor is held on, so its pin can be found by eye */
    rt_light_test = (menu_open && mpage == MP_LIGHTS && mitems[msel].id >= MI_LIGHT0 && mitems[msel].id < MI_LIGHT0 + 8) ? mitems[msel].id - MI_LIGHT0 : -1;
}
static void menu_place(void) {                          /* centred on the game window */
    if (!mwnd) return;
    RECT cr; POINT p = { 0, 0 }; GetClientRect(hwnd, &cr); ClientToScreen(hwnd, &p);
    int w = 620, h = 790;                                /* room for the main page's 24 lines and the two help lines */
    SetWindowPos(mwnd, HWND_TOP, p.x + (cr.right - w) / 2, p.y + (cr.bottom - h) / 2, w, h, SWP_NOACTIVATE);
}
/* rebuild the page and repaint / close the menu */
static void menu_redraw(void) { menu_build(); if (mwnd) InvalidateRect(mwnd, 0, FALSE); }
/* hide the Tab menu (settings are saved by whoever calls this) */
static void menu_close(void) { menu_open = 0; }

/* ---- Timing page (Tab menu -> Timing): the timing offset (rt.c) and two ways to find it.
 * "Use the last song's median": the timing breakdown (rt.c) knows how early or late your
 * steps were (the median) in the song just played; Enter adds that to the offset. This is the
 * measure that counts, since it is taken in the game itself.
 * "Tap test": 20 clicks, two a second, on a second sound output of its own (the game's is
 * paused while the menu is open); you tap an arrow or Space on each. The first 4 clicks are
 * for finding the beat; from the rest, the middle value (median) of how long after its click
 * each tap came is taken. When each click really left the PC is worked out from the sound
 * card's own count of samples played (waveOutGetPosition), not from when the sound was
 * handed over. The result is shown and logged; it does not change the offset (it did at
 * first: see tap_stop). People tap a little ahead of a click as a rule. */
static void menu_redraw(void);
/* when the test's first sample was played: by the sound card's count if it gave one, else when the sound was handed over */
static double tap_zero(void) { return tap_p0 < 1e299 ? tap_p0 : tap_w0; }
/* end the tap test; done = it ran to the end (work out the result), 0 = stopped by hand */
static void tap_stop(int done) {
    if (!tap_on) return;
    tap_on = 0;
    if (tap_wo) { waveOutReset(tap_wo); waveOutUnprepareHeader(tap_wo, &tap_hdr, sizeof tap_hdr); waveOutClose(tap_wo); tap_wo = 0; }
    free(tap_buf); tap_buf = 0;
    if (!done) { snprintf(tap_msg, sizeof tap_msg, "stopped  (Enter: start again)"); return; }
    /* One tap per click: each click (the first 4 don't count) takes the tap nearest to it, so a
     * click tapped twice doesn't count twice, and at least 6 different clicks must have one
     * (before, every tap counted, so two taps around each of 3 clicks passed). */
    double d[TAP_CLICKS]; int n = 0;
    for (int k = 4; k < TAP_CLICKS; k++) {
        double best = 1e9;
        for (int i = 0; i < tap_n; i++) {
            double rel = (tap_times[i] - tap_zero() - TAP_LEAD) / TAP_PERIOD;
            if ((int)floor(rel + 0.5) == k && fabs(rel - k) < fabs(best)) best = rel - k;
        }
        if (best < 1e8) d[n++] = best * TAP_PERIOD * 1000.0;
    }
    if (n < 6) { snprintf(tap_msg, sizeof tap_msg, "taps on only %d clicks (6 needed) - Enter: again", n); return; }
    for (int i = 1; i < n; i++) { double x = d[i]; int j = i; while (j > 0 && d[j - 1] > x) { d[j] = d[j - 1]; j--; } d[j] = x; }   /* sort */
    double med = n & 1 ? d[n / 2] : (d[n / 2 - 1] + d[n / 2]) / 2;
    /* reported only, the offset is not touched: a delay measured outside a song turned out a poor guide to the offset
     * (the camera test's +82 ms on the player's PC, when songs said about 0 to +18) */
    snprintf(tap_msg, sizeof tap_msg, "taps %+d ms from the clicks (%d taps)", (int)floor(med + 0.5), n);
    fprintf(stderr, "[timing] tap test: %d clicks with a tap, median %.1f ms after the click (the game keeps %d ms of sound queued); the timing offset was not changed\n", n, med, PRIME * BUFFRAMES / 48);
}
/* start the tap test: build the 20 clicks as one stretch of sound and play it */
static void tap_start(void) {
    WAVEFORMATEX f; memset(&f, 0, sizeof f);
    f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = 2; f.nSamplesPerSec = 48000; f.wBitsPerSample = 16; f.nBlockAlign = 4; f.nAvgBytesPerSec = 48000 * 4;
    int frames = (int)((TAP_LEAD + TAP_CLICKS * TAP_PERIOD + 0.5) * 48000);
    tap_buf = calloc((size_t)frames, 4);
    if (!tap_buf || waveOutOpen(&tap_wo, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) { free(tap_buf); tap_buf = 0; tap_wo = 0; snprintf(tap_msg, sizeof tap_msg, "no sound output for the test"); return; }
    for (int k = 0; k < TAP_CLICKS; k++) {               /* a click: 25 ms of a 1 kHz tone (the first of each 4 higher), fading out */
        int at = (int)((TAP_LEAD + k * TAP_PERIOD) * 48000); double hz = k % 4 == 0 ? 1500.0 : 1000.0;
        for (int i = 0; i < 1200; i++) { int v = (int)(sin(i * hz * 6.283185307 / 48000.0) * 12000.0 * (1200 - i) / 1200.0 * opt_volume / 100.0);
            tap_buf[(at + i) * 2] = tap_buf[(at + i) * 2 + 1] = (int16_t)v; }
    }
    memset(&tap_hdr, 0, sizeof tap_hdr); tap_hdr.lpData = (LPSTR)tap_buf; tap_hdr.dwBufferLength = (DWORD)frames * 4;
    waveOutPrepareHeader(tap_wo, &tap_hdr, sizeof tap_hdr); waveOutWrite(tap_wo, &tap_hdr, sizeof tap_hdr);
    tap_w0 = raw_time(); tap_p0 = 1e300; tap_n = 0; tap_prev = 0xFFFFFFFFu; tap_on = 1; tap_msg[0] = 0;
}
/* Taps in the tap test and the camera test (changed after a code review): a tap is a NEW
 * press of any one arrow (either pad) or Space - each panel is followed on its own, so holding
 * one arrow no longer hides taps on another (before, everything was one pressed / released
 * flag). Panels that go down together in one look (a jump) are one tap. */
static unsigned tap_panels(void) {                       /* every arrow of both pads and Space, one bit each */
    unsigned b = fast_arrows(0) >> 4 | (fast_arrows(1) >> 4) << 4;
    if (GetAsyncKeyState(VK_SPACE) & 0x8000) b |= 0x100;
    return b;
}
/* while the test runs (called every millisecond from the menu's loop): follow the sound card's count of samples played, and note each new tap */
static void tap_poll(void) {
    if (!tap_on) return;
    double t = raw_time();
    MMTIME mm; memset(&mm, 0, sizeof mm); mm.wType = TIME_SAMPLES;
    if (waveOutGetPosition(tap_wo, &mm, sizeof mm) == MMSYSERR_NOERROR && mm.wType == TIME_SAMPLES && mm.u.sample > 0) {
        double start = t - mm.u.sample / 48000.0;        /* when sample 0 was played, going by this reading; the count moves in steps, so the earliest answer is the true one */
        if (start < tap_p0) tap_p0 = start;
    }
    unsigned b = tap_panels();
    if ((b & ~tap_prev) && tap_prev != 0xFFFFFFFFu && tap_n < 64) { tap_times[tap_n++] = t; menu_redraw(); }   /* a panel newly down (several at once = one tap); 0xFFFFFFFF: what is held at the start isn't a tap */
    tap_prev = b;
    if (t - tap_w0 > TAP_LEAD + TAP_CLICKS * TAP_PERIOD + 0.6) { tap_stop(1); menu_redraw(); }
}
/* ---- Camera test (Timing page): measuring this PC's delays with a phone.
 * You film the screen with the phone's slow-motion camera (240 pictures a second, with
 * sound) while this runs, then give the video to calibrate.bat (songtools/camcal.py), which
 * finds the flashes and the sounds in it and reports the two delays. It does NOT set the
 * timing offset: the two added up were tried as one on the player's PC (+82 ms) and were
 * far off - the next two songs came out 89 and 64 ms early on average, i.e. the right
 * offset there was near 0 to +18 - so the offset is found from songs ("Use the last
 * song's average"), and this test is for seeing how well sound and picture match.
 * Two parts, in one go:
 *  1. 10 beats, one a second: the game window flashes white for a tenth of a second and a
 *     click is played. The click is put as far behind the flash as the game keeps its sound
 *     queued (the Audio page's "Sound delay"), so the video shows what a beat in the game
 *     looks and sounds like on this PC: how far the sound is behind the picture.
 *  2. The window turns dark blue: now tap an arrow (or Space) 10 times, a second or so apart,
 *     hard enough for the phone to hear. Each tap flashes the window at once: the video
 *     shows how long after the tap's sound the screen answers.
 * The flashes go through the GPU renderer's own way of showing a picture (gs.c
 * rt_gs_flash + SwapBuffers), as the game's pictures do; without it, they are painted on
 * the window. The menu's own window flashes too (small game windows are mostly behind it).
 * Presses are looked for every millisecond, as precise step timing does.
 * NOT YET RUN on a PC. */
#define CAM_BEATS 10
#define CAM_LEAD 1.5                                     /* seconds of black before the first beat */
#define CAM_FLASH 0.1                                    /* seconds a flash stays on */
static int cam_shown = -1, cam_presses; static double cam_press_t, cam_part2_t; static unsigned cam_prev;
extern int rt_gs_flash(float r, float g, float b);
/* show one colour in the game window (0 black, 1 white, 2 dark blue) and in the menu's window */
static void cam_show(int what) {
    if (what == cam_shown) return;
    cam_shown = what;
    float v = what == 1 ? 1.0f : 0.0f, b = what == 2 ? 0.35f : v;
    if (rt_gs_flash(v, v, b)) SwapBuffers(gldc);
    else if (hwnd) { HDC dc = GetDC(hwnd); RECT cr; GetClientRect(hwnd, &cr); HBRUSH br = CreateSolidBrush(what == 1 ? RGB(255, 255, 255) : what == 2 ? RGB(0, 0, 90) : RGB(0, 0, 0));
                     FillRect(dc, &cr, br); DeleteObject(br); ReleaseDC(hwnd, dc); }
    if (mwnd) { InvalidateRect(mwnd, 0, FALSE); UpdateWindow(mwnd); }   /* (menu_paint fills it with the same colour while the test runs) */
}
/* end the camera test */
static void cam_stop(const char *msg) {
    if (!cam_on) return;
    cam_on = 0; cam_shown = -1;
    if (tap_wo) { waveOutReset(tap_wo); waveOutUnprepareHeader(tap_wo, &tap_hdr, sizeof tap_hdr); waveOutClose(tap_wo); tap_wo = 0; }
    free(tap_buf); tap_buf = 0;
    snprintf(cam_msg, sizeof cam_msg, "%s", msg);
    if (rt_gs_flash(0, 0, 0)) SwapBuffers(gldc);
}
/* start the camera test: the 10 clicks as one stretch of sound (on the tap test's sound output), each the game's sound queue later than its flash */
static void cam_start(void) {
    WAVEFORMATEX f; memset(&f, 0, sizeof f);
    f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = 2; f.nSamplesPerSec = 48000; f.wBitsPerSample = 16; f.nBlockAlign = 4; f.nAvgBytesPerSec = 48000 * 4;
    int frames = (int)((CAM_LEAD + CAM_BEATS + 1.0) * 48000), queue = PRIME * BUFFRAMES;   /* queue: in samples */
    tap_buf = calloc((size_t)frames, 4);
    if (!tap_buf || waveOutOpen(&tap_wo, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) { free(tap_buf); tap_buf = 0; tap_wo = 0; snprintf(cam_msg, sizeof cam_msg, "no sound output for the test"); return; }
    for (int k = 0; k < CAM_BEATS; k++) {                /* a click: 30 ms of a 1 kHz tone at full strength, then cut (calibrate looks for that tone) */
        int at = (int)((CAM_LEAD + k) * 48000) + queue;
        for (int i = 0; i < 1440; i++) { int v = (int)(sin(i * 1000.0 * 6.283185307 / 48000.0) * 16000.0 * opt_volume / 100.0);
            tap_buf[(at + i) * 2] = tap_buf[(at + i) * 2 + 1] = (int16_t)v; }
    }
    memset(&tap_hdr, 0, sizeof tap_hdr); tap_hdr.lpData = (LPSTR)tap_buf; tap_hdr.dwBufferLength = (DWORD)frames * 4;
    waveOutPrepareHeader(tap_wo, &tap_hdr, sizeof tap_hdr); waveOutWrite(tap_wo, &tap_hdr, sizeof tap_hdr);
    tap_w0 = raw_time(); tap_p0 = 1e300;
    cam_on = 1; cam_shown = -1; cam_presses = 0; cam_press_t = 0; cam_part2_t = 0; cam_prev = 0xFFFFFFFFu; cam_msg[0] = 0;
    cam_show(0);
}
/* while the camera test runs (every millisecond from the menu's loop): part 1's flashes on the beat, then part 2's on each tap */
static void cam_poll(void) {
    if (!cam_on) return;
    double t = raw_time();
    if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) { cam_stop("stopped  (Enter: start again)"); menu_redraw(); return; }
    MMTIME mm; memset(&mm, 0, sizeof mm); mm.wType = TIME_SAMPLES;
    if (waveOutGetPosition(tap_wo, &mm, sizeof mm) == MMSYSERR_NOERROR && mm.wType == TIME_SAMPLES && mm.u.sample > 0) {
        double start = t - mm.u.sample / 48000.0; if (start < tap_p0) tap_p0 = start;   /* (as in the tap test: when sample 0 was played) */
    }
    double rel = t - tap_zero() - CAM_LEAD;              /* seconds since the first beat */
    if (rel < CAM_BEATS - 1 + 0.5) {                     /* part 1 */
        int k = (int)floor(rel);
        cam_show(rel >= 0 && k < CAM_BEATS && rel - k < CAM_FLASH ? 1 : 0);
        return;
    }
    if (!cam_part2_t) cam_part2_t = t;                   /* part 2 */
    unsigned b = tap_panels();                           /* (a new press of any one panel, as in the tap test) */
    if ((b & ~cam_prev) && cam_prev != 0xFFFFFFFFu) { cam_press_t = t; cam_presses++; }
    cam_prev = b;
    cam_show(cam_press_t && t - cam_press_t < CAM_FLASH ? 1 : 2);
    if ((cam_presses >= 10 && t - cam_press_t > 0.5) || t - cam_part2_t > 30) {
        cam_stop(cam_presses >= 3 ? "done - give the video to calibrate.bat" : "done (no taps seen) - give the video to calibrate.bat"); menu_redraw(); }
}
/* dir: -1 Left, +1 Right, 0 Enter */
static void menu_change(int id, int dir) {
    switch (id) {
    case MI_RESUME: if (dir == 0) menu_close(); break;
    case MI_VIDEO: if (dir >= 0) { mpage = MP_VIDEO; msel = 0; } break;
    case MI_AUDIO: if (dir >= 0) { mpage = MP_AUDIO; msel = 0; } break;
    case MI_KEYS1: if (dir >= 0) { mpage = MP_KEYS1; msel = 0; } break;
    case MI_KEYS2: if (dir >= 0) { mpage = MP_KEYS2; msel = 0; } break;
    case MI_PAD: if (dir >= 0) { mpage = MP_PAD; msel = 0; } break;
    case MI_FPSSCREEN: rt_opt_fps_overlay = !fps_screen_on(); break;
    case MI_UNLOCK: rt_opt_unlock_all = (rt_opt_unlock_all + (dir < 0 ? 2 : 1)) % 3; break;   /* Off -> All songs -> Everything (Left goes back) */
    case MI_AUTOPAGE: if (dir >= 0) { mpage = MP_AUTO; msel = 0; } break;
    case MI_AUTO: rt_opt_autoplay = !rt_opt_autoplay; break;
    case MI_LIGHTS: if (dir >= 0) { mpage = MP_LIGHTS; msel = 0; rt_lights_rescan(); } break;
    case MI_LIGHTSON: rt_lights_on = !rt_lights_on; break;
    case MI_LIGHTBOARD: if (dir == 0) { rt_lights_rescan(); Sleep(150); } break;
    case MI_CENTER: rt_opt_center = !rt_opt_center; break;
    case MI_PRECISE: rt_opt_precise = !rt_opt_precise; break;
    case MI_TIMING: if (dir >= 0) { mpage = MP_TIMING; msel = 0; } break;
    case MI_OFFSET: if (dir == 0) rt_opt_offset_ms = 0;   /* Enter: back to 0 */
        rt_opt_offset_ms += dir; if (rt_opt_offset_ms > 200) rt_opt_offset_ms = 200; if (rt_opt_offset_ms < -200) rt_opt_offset_ms = -200; break;   /* Left / Right: 1 ms a press */
    case MI_TAPTEST: if (dir == 0 && !cam_on) { if (tap_on) tap_stop(0); else tap_start(); } break;
    case MI_CAMTEST: if (dir == 0 && !tap_on && !cam_on) cam_start(); break;
    case MI_CALSONG: if (dir == 0) { int mk, st = rt_cal_status(&mk); rt_cal_arm(st == 0 || st == 3 ? 1 : 0); } break;   /* Enter: arm / off */
    case MI_USEAVG: if (dir == 0 && !avg_used) {         /* add the last song's median lateness to the offset (once per song) */
        double a; int n = rt_stats_median(&a);
        if (n >= 20) { rt_opt_offset_ms += (int)(a < 0 ? a - 0.5 : a + 0.5);
            if (rt_opt_offset_ms > 200) rt_opt_offset_ms = 200; if (rt_opt_offset_ms < -200) rt_opt_offset_ms = -200; avg_used = 1; avg_serial = rt_stats_serial; } } break;
    case MI_STATS: rt_opt_stats = !rt_opt_stats; break;
    case MI_VIDSMOOTH: { extern int rt_opt_vidsmooth; rt_opt_vidsmooth = !rt_opt_vidsmooth; } break;   /* video smoothing (gs.c) */
    case MI_HZ120: { extern int rt_opt_hz120; rt_opt_hz120 = !rt_opt_hz120; } break;   /* 120 fps arrows (gs_gl.h) */
    case MI_PROFILES: if (dir >= 0) { mpage = MP_PROFILES; msel = 0; prof_scan(); } break;
    case MI_PROF1: case MI_PROF2: prof_cycle(id - MI_PROF1, dir); break;
    case MI_PROFNEW: if (dir == 0) { prof_entry = 1; prof_typing[0] = 0; } break;
    case MI_GHOST: rt_opt_ghost = (rt_opt_ghost + (dir < 0 ? 2 : 1)) % 3; rt_profiles_changed(); break;   /* Off -> P2 side -> P1 side (Left goes back); the side you play decides whose scores */
    case MI_WHEEL: { extern void rt_wheel_poll(void); rt_wheel_request = dir < 0 ? -3 : -2; rt_wheel_poll(); } break;   /* noted now; the songs change when the song list next loads */
    case MI_EARLYLATE: rt_opt_earlylate = (rt_opt_earlylate + (dir < 0 ? 2 : 1)) % 3; break;
    case MI_FPS: opt_showfps = !opt_showfps; if (!opt_showfps) SetWindowTextA(hwnd, "DDR X recomp"); break;
    case MI_DEFAULTS: if (dir == 0) { memset(keymap, 0, sizeof keymap); default_keys(); memcpy(joymap, joymap_default, sizeof joymap); keys_saved = 1; wheel_key[0] = VK_F2; wheel_key[1] = VK_F3; } break;
    case MI_QUIT: if (dir == 0) { quit = 1; menu_close(); } break;
    case MI_FULL: toggle_fullscreen(hwnd); opt_fullscreen = fullscreen; menu_place(); break;
    case MI_VSYNC: if (swap_interval) { opt_vsync = !opt_vsync; swap_interval(opt_vsync); } break;
    case MI_SCALE: opt_scale += dir ? dir : 1; if (opt_scale > 4) opt_scale = dir ? 4 : 1; if (opt_scale < 1) opt_scale = 1; break;
    case MI_VOLUME: opt_volume += dir * 5; if (opt_volume > 100) opt_volume = 100; if (opt_volume < 0) opt_volume = 0; break;
    case MI_REVERB: rt_opt_reverb = !reverb_on(); break;
    case MI_LIMITER: rt_opt_limiter = !limiter_on(); break;
    case MI_DELAY: if (dir) set_audio_ms(opt_audioms + dir * 5); break;
    case MI_BACK: if (dir == 0) { mpage = MP_MAIN; msel = 0; } break;
    case MI_FIND: if (dir >= 0) { mpage = MP_FIND; msel = 0; find_q[0] = 0; find_page = 0; } break;
    case MI_FINDNEXT: if (dir >= 0) { find_page++; msel = find_page > 0 ? 2 : 1; } break;               /* Enter or Right: the next page (first song highlighted) */
    case MI_FINDPREV: if (dir <= 0) { find_page--; msel = find_page > 0 ? 2 : 1; } break;               /* Enter or Left: the page before */
    case MI_FINDQ: if (dir == 0 && mcount > 2 && mitems[1].id == MI_FIND0) menu_change(MI_FIND0, 0); break;   /* Enter on the search line: the first song */
    case MI_FINDMORE: break;
    default:
        if (id >= MI_SHARE0 && id < MI_SHARE0 + 5) {     /* Left/Right: 5% steps; the others make room so the total stays 100% */
            int i = id - MI_SHARE0, sum = 0; for (int k = 0; k < 5; k++) sum += rt_opt_ap_share[k];
            if (sum != 100) { for (int k = 0; k < 5; k++) rt_opt_ap_share[k] = sum ? rt_opt_ap_share[k] * 100 / sum : (k == 0 ? 100 : 0);
                sum = 0; for (int k = 0; k < 5; k++) sum += rt_opt_ap_share[k]; rt_opt_ap_share[0] += 100 - sum; }
            int step = dir ? dir * 5 : 5, nv = rt_opt_ap_share[i] + step;
            if (nv < 0 || nv > 100) break;
            rt_opt_ap_share[i] = nv;
            for (int left = step, k = (i + 1) % 5; left && k != i; k = (k + 1) % 5) {   /* take from (or give to) the next ones in turn */
                int take = left > 0 ? (rt_opt_ap_share[k] < left ? rt_opt_ap_share[k] : left) : left;
                rt_opt_ap_share[k] -= take; left -= take;
            }
            break;
        }
        if (id >= MI_LIGHT0 && id < MI_LIGHT0 + 8) {     /* Left/Right: the pin, one at a time (hold the key to run); Enter or Delete-like: none */
            int i = id - MI_LIGHT0, top = rt_lights_pins();
            if (dir == 0) rt_light_pin[i] = 0;
            else { rt_light_pin[i] += dir; if (rt_light_pin[i] > top) rt_light_pin[i] = 0; if (rt_light_pin[i] < 0) rt_light_pin[i] = top; }
            break;
        }
        if (id >= MI_FIND0 && id < MI_FIND0 + FIND_MAX) {  /* a song picked: to its wheel, cursor on it, back to the game; Left/Right: page */
            if (dir == 0) { int i = find_page * FIND_MAX + (id - MI_FIND0); rt_song_goto(find_w[i], find_s[i]); menu_close(); }
            else if (dir < 0 && find_page > 0) { find_page--; msel = find_page > 0 ? 2 : 1; }
            else if (dir > 0) { int any = 0; for (int k = 0; k < mcount; k++) any |= mitems[k].id == MI_FINDNEXT; if (any) { find_page++; msel = find_page > 0 ? 2 : 1; } }
            break;
        }
        if (id == MI_SHARE0 + 9) { if (dir == 0) { rt_opt_ap_share[0] = 100; for (int k = 1; k < 5; k++) rt_opt_ap_share[k] = 0; } break; }
        if (dir != 0) break;
        if ((id >= MI_KEY0 && id < MI_KEY0 + 14) || id == MI_WKEY0 || id == MI_WKEY0 + 1) mcapture = id;
        else if (id >= MI_BTN0 && id < MI_BTN0 + 14) {
            mcapture = id;                              /* remember what is held now: only a new press counts */
            for (int p = 0; p < 2; p++) { JOYINFOEX ji; memset(&ji, 0, sizeof ji); ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
                mjoy_start[p] = (joyids[p] >= 0 && joyGetPosEx((UINT)joyids[p], &ji) == JOYERR_NOERROR) ? ji.dwButtons : 0; }
        }
        break;
    }
}
/* a key while the menu is open: Up / Down move, Left / Right / Enter change the line, Esc / Tab go back; while a line waits for a new key or button, that press is taken instead */
static void menu_key(WPARAM vk) {
    if (!menu_open) return;
    if (prof_entry) {                                    /* typing a new profile's name */
        size_t l = strlen(prof_typing);
        int shift = GetKeyState(VK_SHIFT) < 0;
        if (vk == VK_ESCAPE) prof_entry = 0;
        else if (vk == VK_BACK) { if (l) prof_typing[l - 1] = 0; }
        else if (vk == VK_RETURN) {
            while (l && prof_typing[l - 1] == ' ') prof_typing[--l] = 0;   /* (no trailing spaces: Windows drops them from folder names) */
            if (l) { char d[48]; CreateDirectoryA("profiles", 0); snprintf(d, sizeof d, "profiles\\%s", prof_typing); CreateDirectoryA(d, 0); prof_scan(); }
            prof_entry = 0;
        }
        else if (l < 16 && ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') || vk == VK_SPACE || vk == VK_OEM_MINUS)) {
            char ch = vk == VK_SPACE ? ' ' : vk == VK_OEM_MINUS ? (shift ? '_' : '-') : (vk >= 'A' && vk <= 'Z' && !shift) ? (char)(vk - 'A' + 'a') : (char)vk;
            if (!(ch == ' ' && l == 0)) { prof_typing[l] = ch; prof_typing[l + 1] = 0; }
        }
        menu_redraw(); return;
    }
    if (mcapture >= MI_KEY0 && mcapture < MI_KEY0 + 14) {          /* waiting for a keyboard key */
        int port = mpage == MP_KEYS2; uint16_t mask = padnames[mcapture - MI_KEY0].m;
        if (vk == VK_ESCAPE) mcapture = 0;
        else if (vk == VK_TAB || vk == VK_F11 || vk >= 256) { /* kept for the menu / full screen */ }
        else {
            for (int k = 0; k < 256; k++) if (keymap[port][k] == mask) keymap[port][k] = 0;   /* one key per button from the menu */
            if (vk != VK_DELETE) { keymap[0][vk] = keymap[1][vk] = 0; keymap[port][vk] = mask; }   /* Delete = no key */
            keys_saved = 1; mcapture = 0;
        }
        menu_redraw(); return;
    }
    if (mcapture == MI_WKEY0 || mcapture == MI_WKEY0 + 1) {         /* waiting for a song wheel key */
        int i = mcapture - MI_WKEY0;
        if (vk == VK_ESCAPE) mcapture = 0;
        else if (vk == VK_TAB || vk == VK_F11 || vk >= 256) { /* kept for the menu / full screen */ }
        else {
            wheel_key[i] = vk == VK_DELETE ? 0 : (int)vk;      /* Delete = no key */
            if (wheel_key[i] && wheel_key[1 - i] == wheel_key[i]) wheel_key[1 - i] = 0;   /* one key can't do both */
            mcapture = 0;
        }
        menu_redraw(); return;
    }
    if (mcapture >= MI_BTN0) {                                     /* waiting for a controller button (menu_poll) */
        if (vk == VK_ESCAPE) mcapture = 0;
        else if (vk == VK_DELETE) { uint16_t mask = padnames[mcapture - MI_BTN0].m; for (int b = 0; b < 32; b++) if (joymap[b] == mask) joymap[b] = 0; keys_saved = 1; mcapture = 0; }
        menu_redraw(); return;
    }
    if (mpage == MP_FIND) {                              /* Find a song: letters, digits and space are typed into the search; Backspace takes one back */
        size_t l = strlen(find_q);
        if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') || (vk == VK_SPACE && l)) {
            find_page = 0;
            if (l < sizeof find_q - 1) { find_q[l] = vk == VK_SPACE ? ' ' : (vk >= 'A' && vk <= 'Z') ? (char)(vk - 'A' + 'a') : (char)vk; find_q[l + 1] = 0; }
            menu_build(); msel = mcount > 2 && mitems[1].id == MI_FIND0 ? 1 : 0;   /* the first song is highlighted: Enter goes to it */
            menu_redraw(); return;
        }
        if (vk == VK_BACK && l) { find_q[l - 1] = 0; find_page = 0; menu_build(); msel = mcount > 2 && mitems[1].id == MI_FIND0 ? 1 : 0; menu_redraw(); return; }
    }
    if (cam_on) return;                                  /* camera test running: keys are read by cam_poll (Esc stops it) */
    if (tap_on) {                                        /* tap test running: the arrows and Space are taps (tap_poll); Esc or Enter stops it */
        if (vk == VK_ESCAPE || vk == VK_RETURN) { tap_stop(0); menu_redraw(); }
        return;
    }
    switch (vk) {
    case VK_UP: msel = (msel + mcount - 1) % mcount; break;
    case VK_DOWN: msel = (msel + 1) % mcount; break;
    case VK_LEFT: menu_change(mitems[msel].id, -1); break;
    case VK_RIGHT: menu_change(mitems[msel].id, 1); break;
    case VK_RETURN: case VK_SPACE: menu_change(mitems[msel].id, 0); break;
    case VK_ESCAPE: case VK_TAB: case VK_BACK: if (mpage == MP_MAIN) menu_close(); else { mpage = MP_MAIN; msel = 0; } break;
    }
    menu_redraw();
}
/* controller: steer the menu, or (while a button is being set) take the next new button press */
static void menu_poll(void) {
    if (mcapture >= MI_BTN0) {
        for (int p = 0; p < 2; p++) {
            JOYINFOEX ji; memset(&ji, 0, sizeof ji); ji.dwSize = sizeof ji; ji.dwFlags = JOY_RETURNALL;
            if (joyids[p] < 0 || joyGetPosEx((UINT)joyids[p], &ji) != JOYERR_NOERROR) continue;
            DWORD fresh = ji.dwButtons & ~mjoy_start[p]; mjoy_start[p] &= ji.dwButtons;
            for (int b = 0; b < 32; b++) if (fresh & (1u << b)) {
                uint16_t mask = padnames[mcapture - MI_BTN0].m;
                for (int o = 0; o < 32; o++) if (joymap[o] == mask) joymap[o] = 0;
                joymap[b] = mask; keys_saved = 1; mcapture = 0; mpad_prev = 0xFFFF; menu_redraw(); return;
            }
        }
        return;
    }
    if (mcapture || tap_on || cam_on) return;            /* (tap / camera test: pad arrows are taps, not menu moves) */
    uint16_t b = (uint16_t)(xinput_buttons(0) | joy_buttons(0)), hit = (uint16_t)(b & ~mpad_prev); mpad_prev = b;
    if (hit & 0x0010) menu_key(VK_UP);
    if (hit & 0x0040) menu_key(VK_DOWN);
    if (hit & 0x0080) menu_key(VK_LEFT);
    if (hit & 0x0020) menu_key(VK_RIGHT);
    if (hit & 0x4000) menu_key(VK_RETURN);
    if (hit & 0x2000) menu_key(VK_ESCAPE);
}
/* draw the menu (GDI, off-screen first so it doesn't flicker) */
static void menu_paint(HWND h) {
    PAINTSTRUCT ps; HDC wdc = BeginPaint(h, &ps);
    RECT cr; GetClientRect(h, &cr);
    HDC dc = CreateCompatibleDC(wdc); HBITMAP bm = CreateCompatibleBitmap(wdc, cr.right, cr.bottom);   /* drawn off screen, shown in one go */
    HGDIOBJ oldbm = SelectObject(dc, bm);
    HBRUSH bg = CreateSolidBrush(RGB(24, 24, 32)), hi = CreateSolidBrush(RGB(60, 70, 120));
    if (cam_on) {                                        /* camera test: the whole window in the test's colour, nothing else (cam_show) */
        HBRUSH cb = CreateSolidBrush(cam_shown == 1 ? RGB(255, 255, 255) : cam_shown == 2 ? RGB(0, 0, 90) : RGB(0, 0, 0));
        FillRect(wdc, &cr, cb); DeleteObject(cb); DeleteObject(bg); DeleteObject(hi); SelectObject(dc, oldbm); DeleteObject(bm); DeleteDC(dc);
        EndPaint(h, &ps); return;
    }
    FillRect(dc, &cr, bg);
    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ oldf = SelectObject(dc, mfont_big);
    static const char *titles[] = { "PC OPTIONS", "PC OPTIONS - VIDEO", "PC OPTIONS - AUDIO", "PC OPTIONS - KEYBOARD, PLAYER 1", "PC OPTIONS - KEYBOARD, PLAYER 2", "PC OPTIONS - CONTROLLER / DANCE MAT", "PC OPTIONS - AUTOPLAY", "PC OPTIONS - PAD LIGHTS", "PC OPTIONS - PROFILES", "PC OPTIONS - TIMING", "PC OPTIONS - FIND A SONG" };   /* one per page, in MP_ order */
    SetTextColor(dc, RGB(255, 200, 60)); TextOutA(dc, 24, 16, titles[mpage], (int)strlen(titles[mpage]));
    SelectObject(dc, mfont);
    int y = 62, row = 26;
    for (int i = 0; i < mcount; i++, y += row) {
        if (i == msel) { RECT r = { 12, y - 2, cr.right - 12, y + row - 4 }; FillRect(dc, &r, hi); }
        SetTextColor(dc, i == msel ? RGB(255, 255, 255) : RGB(200, 200, 210));
        text_u8(dc, 24, y, mitems[i].label);
        SetTextColor(dc, i == msel ? RGB(255, 230, 120) : RGB(150, 200, 255));
        text_u8(dc, 340, y, mitems[i].value);
    }
    const char *hint = "Up/Down: select    Left/Right: change    Enter: OK    Esc or Tab: back / close";
    const char *hint2 = "The game is paused while this menu is open.";
    if (mcapture >= MI_BTN0) { hint = "Press the controller / mat button to use.   Esc: cancel   Delete: none"; hint2 = (joyids[0] < 0 && joyids[1] < 0) ? "No mat or non-Xbox controller found. Xbox controllers use a fixed layout." : "Xbox controllers use a fixed layout and are not changed here."; }
    else if (mcapture) { hint = "Press the key to use.   Esc: cancel   Delete: none"; hint2 = "Tab and F11 can't be used (menu and full screen)."; }
    else if (mpage == MP_PAD) hint2 = "For dance mats and PS2-to-USB adapters. Xbox controllers use a fixed layout.";
    else if (mpage == MP_LIGHTS) { hint = "Left/Right: change the pin (hold to run)    Enter: none    Esc: back"; hint2 = "The light for the highlighted arrow stays on, so you can see which pin is which."; }
    else if (mpage == MP_TIMING && mitems[msel].id == MI_CAMTEST) { hint = "Start filming in slow motion, then Enter: 10 flashes with clicks, then tap an arrow 10 times.";
                                   hint2 = "Afterwards copy the video to this PC and drop it on calibrate.bat."; }
    else if (mpage == MP_TIMING) { hint = tap_on ? "Tap an arrow or Space on every click.   Esc or Enter: stop" : "Left/Right: offset 1 ms at a time (Enter on it: back to 0)    Esc: back";
                                   hint2 = "Late on everything? Raise the offset. Best: play a song, then \"Use the last song's median\"."; }
    else if (mpage == MP_FIND) { hint = "Type part of a title   Up/Down: pick   Left/Right: page   Enter: go   Esc: back";
                                 hint2 = "It switches to the song's wheel and puts the song select cursor on it."; }
    else if (mpage == MP_AUTO) hint2 = "Share of steps per judgment (Left/Right). Freeze arrows always finish O.K.";
    else if (mpage == MP_PROFILES) { hint = prof_entry ? "Type the name (letters, digits, space, - and _).   Enter: make it   Esc: cancel" : "Left/Right: choose the profile    Esc: back";
                                     hint2 = "Scores follow the side you play (from the next song list); ghosts follow each player."; }
    SetTextColor(dc, RGB(140, 140, 150));
    TextOutA(dc, 24, cr.bottom - 56, hint, (int)strlen(hint)); TextOutA(dc, 24, cr.bottom - 32, hint2, (int)strlen(hint2));
    BitBlt(wdc, 0, 0, cr.right, cr.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldf); SelectObject(dc, oldbm);
    DeleteObject(bg); DeleteObject(hi); DeleteObject(bm); DeleteDC(dc);
    EndPaint(h, &ps);
}
/* the menu window's messages */
static LRESULT CALLBACK menu_wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_PAINT: menu_paint(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_KEYDOWN: menu_key(w); return 0;
    case WM_CLOSE: menu_close(); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}
/* the menu is closing: the sound as it was before (playing again, or still waiting to fill up) */
static void audio_after_menu(int was_paused) {
    if (!wo) return;
    EnterCriticalSection(&wo_cs);
    paused = was_paused;
    if (!was_paused) {                                   /* refused: stays marked paused, and the sound thread (wo_pump) tries again */
        MMRESULT r = waveOutRestart(wo);
        if (r == MMSYSERR_NOERROR) wo_accepted(); else { paused = 1; wo_refused("to play again after the menu", r); }
    }
    LeaveCriticalSection(&wo_cs);
}
/* open the menu and stay in it until it is closed: the game and its sound are paused, and the time spent here is taken out of the game's clock so nothing jumps afterwards */
static void menu_run(void) {
    if (menu_open || !hwnd) return;
    static int cls;
    if (!cls) {
        WNDCLASSA wc; memset(&wc, 0, sizeof wc);
        wc.lpfnWndProc = menu_wndproc; wc.hInstance = GetModuleHandleA(0); wc.lpszClassName = "ddrxmenu";
        wc.hCursor = LoadCursor(0, IDC_ARROW);
        RegisterClassA(&wc); cls = 1;
        mfont = CreateFontA(19, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");
        mfont_big = CreateFontA(26, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Segoe UI");
    }
    double t0 = raw_time();
    load_controls();
    menu_open = 1; keys_clear(); mpage = MP_MAIN; msel = 0; mcapture = 0;
    int was_paused = 1;                                  /* the sound's state before the menu (restored when it closes) */
    if (wo) { EnterCriticalSection(&wo_cs); was_paused = paused;
              if (!paused) { MMRESULT r = waveOutPause(wo);   /* keep the queued sound for later */
                  if (r != MMSYSERR_NOERROR) fprintf(stderr, "[audio] the sound card refused to pause for the menu (error %u) - the queued sound plays out\n", (unsigned)r); }
              paused = 2; LeaveCriticalSection(&wo_cs); }   /* (2: paused for the menu - the sound thread leaves it alone) */
    mwnd = CreateWindowExA(0, "ddrxmenu", "", WS_POPUP | WS_BORDER, 0, 0, 620, 750, hwnd, 0, GetModuleHandleA(0), 0);
    if (!mwnd) { menu_open = 0; audio_after_menu(was_paused); return; }
    menu_build(); menu_place(); ShowWindow(mwnd, SW_SHOW); SetFocus(mwnd);
    mpad_prev = 0xFFFF;                                  /* buttons held when the menu opens don't count */
    while (menu_open && !quit) {
        MSG msg;
        while (PeekMessageA(&msg, 0, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
        menu_poll();
        { extern void rt_gs_keepalive(void); static double last; double t = raw_time();   /* keep the graphics card awake (gs.c says why) */
          if (t - last > 0.25) { last = t; rt_gs_keepalive(); } }
        if (cam_on) { cam_poll(); Sleep(1); }                /* (camera test: flashes and taps to the millisecond) */
        else if (tap_on) { tap_poll(); Sleep(1); } else Sleep(10);   /* (tap test: taps are looked for every millisecond) */
    }
    tap_stop(0); cam_stop("");
    menu_open = 0; mcapture = 0; rt_light_test = -1;
    if (mwnd) { DestroyWindow(mwnd); mwnd = 0; }
    save_settings();
    keys_clear(); SetFocus(hwnd);
    audio_after_menu(was_paused);
    menu_time_total += raw_time() - t0;
    { extern unsigned long long rt_vblank_count;         /* in the log, so a hiccup right after the menu can be told from any other */
      fprintf(stderr, "[menu] the Tab menu was open for %.1f s, closed at frame %llu\n", raw_time() - t0, rt_vblank_count); }
}

/* ---------------------------------------------------------------- fibers */
struct plat_fiber { void *f; void (*fn)(int); int arg; };
/* fibers (one per game thread, see kernel.c): the starting thread becomes a fiber / a new fiber that starts in fn(arg) / switch to another */
plat_fiber *plat_fiber_main(void) { plat_fiber *p = calloc(1, sizeof *p); p->f = ConvertThreadToFiber(0); return p; }
/* game threads run on Windows fibers: a fiber's first call, make one, switch to one */
static void WINAPI fiber_entry(void *a) { plat_fiber *p = a; p->fn(p->arg); }
plat_fiber *plat_fiber_new(void (*fn)(int), int arg, int stack) {
    plat_fiber *p = calloc(1, sizeof *p); p->fn = fn; p->arg = arg;
    p->f = CreateFiber(stack, fiber_entry, p);
    return p;
}
/* switch to another game thread's fiber */
void plat_fiber_switch(plat_fiber *from, plat_fiber *to) { (void)from; SwitchToFiber(to->f); }
