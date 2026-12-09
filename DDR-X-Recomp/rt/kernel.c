/* DDR X recomp runtime - EE kernel (BIOS) calls done in C ("HLE").
 * Threads run on their own host stacks (fibers, see plat.h); the scheduler follows the PS2
 * rules: the highest-priority ready thread runs (lower number = higher priority),
 * threads only switch when one waits, sleeps, rotates or a better one wakes.
 * Syscall numbers are the standard EE kernel ones (v1 = number, negative = the
 * interrupt-safe "i" version). */
#define _GNU_SOURCE
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include "plat.h"

extern int rt_verbose;
void rt_hw_vblank(int start);       /* hw.c: sets the INTC status bits */

/* ------------------------------------------------------------ threads */
enum { T_FREE, T_DORMANT, T_READY, T_RUN, T_WAIT, T_SUSPEND };
typedef struct {
    int state, prio, wait_sema, wakeups, sleeping;
    u32 entry, stack, stack_size, gp, arg;
    Ctx *ctx; plat_fiber *fib;
} Thread;
#define MAXT 64
static Thread th[MAXT];
static int cur = 0;                  /* running thread */
static u32 heap_end;

typedef struct { int used, count, max, waiters; } Sema;
#define MAXS 256
static Sema sem[MAXS];

typedef struct { u32 fn, arg; int used; } Handler;
static Handler intc_h[16][8], dmac_h[16][8];
static u32 intc_mask = 0, dmac_mask = 0;

#include <stdarg.h>
/* a "[kern]" log line, only with DDRX_VERBOSE */
static void tlog(const char *fmt, ...) {
    if (!rt_verbose) return;
    va_list ap; va_start(ap, fmt); fprintf(stderr, "[kern] "); vfprintf(stderr, fmt, ap); fputc('\n', stderr); va_end(ap);
}

/* Thread starts and ends, always logged (they're rare: a few per song). Added to chase the
 * song video that stops partway on the PC: the movie thread disappears from the [state]
 * line, and this says how it went (returned, exited, terminated or deleted, and by whom). */
static void thread_event(const char *what, int id, u32 ra) {
    extern u64 rt_vblank_count; extern void rt_ipu_line(void);
    static int n; if (n++ > 400) return;                   /* (enough for a long session; stops the log growing) */
    fprintf(stderr, "[thread] vblank %u: %s thread %d (entry %08X prio %d) - by thread %d, called from %08X\n",
            (unsigned)rt_vblank_count, what, id, id >= 0 && id < MAXT ? th[id].entry : 0, id >= 0 && id < MAXT ? th[id].prio : 0, cur, ra);
    if (strcmp(what, "start")) rt_ipu_line();
}
static struct { u32 pc; int t; u32 n; } loops[32];        /* debug: loops seen at interrupt points, last 10 s */
static u32 last_sys[64], last_sys_pc[64];             /* debug: each thread's last syscall, for the log */
/* debug (DDRX_IPUSTAT): list the threads */
void rt_kernel_dump(void) {
    for (int i = 0; i < MAXT; i++) if (th[i].state != T_FREE)
        fprintf(stderr, "  thread %d state %d prio %d sema %d entry %08X%s\n", i, th[i].state, th[i].prio, th[i].wait_sema, th[i].entry, i == cur ? " (running)" : "");
}
/* one-line thread summary for the 10-second log lines: id:state/priority/waited-on sema,
 * last syscall @ address. States: 2 ready 3 running 4 waiting 5 suspended. */
void rt_kernel_line(void) {
    fprintf(stderr, "[state] threads:");
    for (int i = 0; i < MAXT; i++) if (th[i].state != T_FREE && th[i].state != T_DORMANT)
        fprintf(stderr, " %d:%d/p%d/s%d/sys%X@%08X", i, th[i].state, th[i].prio, th[i].wait_sema, last_sys[i & 63], last_sys_pc[i & 63]);
    fprintf(stderr, "\n[state] busiest loops (thread:address x times):");
    for (int k = 0; k < 6; k++) {                            /* top 6 */
        int b = -1; for (int i = 0; i < 32; i++) if (loops[i].n && (b < 0 || loops[i].n > loops[b].n)) b = i;
        if (b < 0) break;
        fprintf(stderr, " %d:%08X x%u", loops[b].t, loops[b].pc, loops[b].n); loops[b].n = 0;
    }
    memset(loops, 0, sizeof loops);
    fputc('\n', stderr);
}
/* pick the best ready thread and switch to it if it isn't the current one */
static void idle(void);
static void reschedule(void) {
    int best = -1; double idle_since = -1;
    for (;;) {
        for (int i = 0; i < MAXT; i++)
            if ((th[i].state == T_READY || th[i].state == T_RUN) && (best < 0 || th[i].prio < th[best].prio)) best = i;
        if (best >= 0) break;
        /* nobody can run: like the real EE, sit idle until an interrupt wakes someone */
        /* deadlock = 20 s of real time with nobody able to run (was counted in idle calls,
         * which on Windows can return quickly - see plat_sleep) */
        if (idle_since < 0) idle_since = plat_time();
        if (plat_time() - idle_since > 20.0) {
            fprintf(stderr, "[kern] deadlock: no thread can run for 20 s\n");
            for (int i = 0; i < MAXT; i++) if (th[i].state != T_FREE)
                fprintf(stderr, "  thread %d state %d prio %d sema %d entry %08X\n", i, th[i].state, th[i].prio, th[i].wait_sema, th[i].entry);
            const char *d = RT_ENV("DDRX_DUMP");          /* debug: DDRX_DUMP=addr,addr,... */
            while (d && *d) { u32 a = strtoul(d, (char **)&d, 16); fprintf(stderr, "  [%08X] = %08X\n", a, MR32(a)); if (*d == ',') d++; else break; }
            exit(4);
        }
        idle();
    }
    if (best == cur && th[cur].state == T_RUN) return;
    if (best == cur) { th[cur].state = T_RUN; return; }
    int old = cur;
    if (th[old].state == T_RUN) th[old].state = T_READY;
    th[best].state = T_RUN; cur = best;
    plat_fiber_switch(th[old].fib, th[best].fib);
}

/* where a new game thread's fiber starts: set up its registers (stack, gp, argument) and run its entry function; a thread that returns goes dormant */
static void thread_trampoline(int id) {
    Thread *t = &th[id]; Ctx *c = t->ctx;
    c->r[29] = t->stack + t->stack_size - 0x10;  /* sp */
    c->r[28] = t->gp; c->r[4] = t->arg; c->r[31] = 0;
    tlog("thread %d starts at %08X", id, t->entry);
    rt_call(c, t->entry);
    tlog("thread %d returned", id);
    thread_event("returned", id, 0);
    t->state = T_DORMANT; reschedule();
}

/* CreateThread: take a free slot and remember what the game asked for; the thread doesn't run until StartThread */
static int new_thread(u32 param) {
    /* ThreadParam: status, func, stack, stack_size, gp_reg, initial_priority, ... */
    for (int i = 1; i < MAXT; i++) if (th[i].state == T_FREE) {
        Thread *t = &th[i]; memset(t, 0, sizeof *t);
        t->entry = MR32(param + 4); t->stack = MR32(param + 8); t->stack_size = MR32(param + 12);
        t->gp = MR32(param + 16); t->prio = MR32(param + 20); t->state = T_DORMANT;
        t->ctx = calloc(1, sizeof(Ctx)); t->ctx->thread = i;
        tlog("CreateThread %d entry %08X prio %d stack %08X+%X", i, t->entry, t->prio, t->stack, t->stack_size);
        return i;
    }
    return -1;
}
/* StartThread: give the thread a fiber and mark it ready */
static void start_thread(int id, u32 arg) {
    Thread *t = &th[id];
    t->arg = arg;
    t->fib = plat_fiber_new(thread_trampoline, id, 8 << 20);   /* 8 MB host stack per game thread */
    t->state = T_READY;
}

/* ------------------------------------------------------------ interrupts
 * VBlank happens 60 times a second of host time. Handlers run on the current host
 * stack with their own register file and a small guest stack at 0x7F000 (kernel RAM
 * is unused by games, so it is safe). */
static int in_handler = 0;
/* alarms (SetAlarm): fire handler(id, ticks, arg) after 'ticks' H-blanks (15734 Hz NTSC) */
typedef struct { int used; double when; u32 fn, arg, ticks; } Alarm;
static Alarm alarms[64];
static void run_alarms(void);
double rt_hw_timers(void (*raise)(int cause));     /* hw.c */
static void raise_intc(int cause);
static double next_vblank = 0;
/* Game time: real time. (A fast-forward through the intro used to live here; it was
 * removed at the player's request. DDRX_SKIPTO=seconds still fast-forwards for automated
 * tests only.) Timers (hw.c) use the same clock. Sound is muted while fast-forwarding. */
#define SKIP_SPEED 8.0
#define SKIP_UNTIL 80.0                                 /* seconds of game time */
int rt_turbo = -1;
static double skip_until = SKIP_UNTIL;
static double v_base_r, v_base_v, v_speed = 1.0;
double rt_now(void) { if (!v_base_r) v_base_r = plat_time(); return v_base_v + (plat_time() - v_base_r) * v_speed; }   /* 0 = first call */
static void set_speed(double sp) { double v = rt_now(); v_base_r = plat_time(); v_base_v = v; v_speed = sp; }
/* game time in seconds (real time, except in DDRX_SKIPTO test runs) */
static double now_s(void) { return rt_now(); }
/* NTSC field rate: 60/1.001 = 59.94 Hz, like a US PS2 (and our hblank timer, 15734 Hz =
 * 262.5 lines x 59.94). Song timing doesn't depend on it (the game times songs with timer 1). */
#define VBLANK_PERIOD (1.001 / 60)
/* 120 fps arrows: when the in-between picture is due (half way to the next V-blank; 0 none).
 * Shown from the same places that check for the V-blank (gs.c rt_gs_half). */
static double next_half;
/* 120 fps arrows: if the in-between picture is due, show it (skipped when the real one is nearly due) */
static void half_check(void) {
    if (!next_half || now_s() < next_half) return;
    next_half = 0;
    if (next_vblank - now_s() < VBLANK_PERIOD / 8) return;     /* (late - the real picture is nearly due: skip it) */
    int was = in_handler; in_handler = 1;
    { extern int rt_gs_half(void); double p0 = plat_time(); rt_gs_half(); rt_prof[5] += plat_time() - p0; }
    in_handler = was;
}
/* start time of the current frame's V-blank (hw.c: timers gated on V-blank count from it) */
double rt_vblank_start(void) { return next_vblank ? next_vblank - VBLANK_PERIOD : 0; }
/* call every handler the game registered for one interrupt cause, each with fresh registers and the small interrupt stack */
static void run_handlers(Handler *list, int cause) {
    static Ctx hc;
    for (int i = 0; i < 8; i++) if (list[i].used) {
        memset(&hc, 0, sizeof hc);
        hc.r[4] = cause; hc.r[5] = list[i].arg; hc.r[29] = 0x7F000; hc.r[28] = th[cur].gp;
        rt_call(&hc, list[i].fn);
    }
}
u64 rt_vblank_count = 0;
static void vblank_now(void);
/* idle: deliver IOP replies first, otherwise wait for the next VBlank */
static void idle(void) {
    extern int rt_iop_pending(void); extern void rt_iop_deliver(void);
    if (rt_iop_pending()) { rt_iop_deliver(); return; }
    { extern void rt_dma_poll(void); rt_dma_poll(); }
    /* a DMA that just finished may have woken a thread (interrupt -> semaphore): run it now
     * instead of sleeping until the next timer tick. Waiting here held up every movie
     * macroblock, so the game ran slower than its music. */
    for (int i = 0; i < MAXT; i++) if (th[i].state == T_READY) return;
    double t = now_s(), wake = next_vblank; int exact = 1;   /* exact: waiting for a picture that is due (V-blank or in-between) */
    if (next_half && next_half < wake) wake = next_half;   /* (120 fps arrows: the in-between picture) */
    /* The game's clock timer ticks every 0.44 ms; its ticks are counted in batches (hw.c),
     * and were in practice taken every 1-2 ms (what a short Sleep() amounts to). So: at
     * most every 1 ms for the timers, and a picture that is due sooner is waited for
     * exactly instead of being overslept by such a nap. */
    double tw = rt_hw_timers(raise_intc); if (tw < t + 0.001) tw = t + 0.001;
    if (tw < wake) { wake = tw; exact = 0; }
    for (int i = 0; i < 64; i++) if (alarms[i].used && alarms[i].when < wake) { wake = alarms[i].when; exact = 0; }
    if (wake > t) { double p0 = plat_time(); if (exact) plat_sleep_exact((wake - t) / v_speed); else plat_sleep((wake - t) / v_speed); rt_prof[0] += plat_time() - p0; }
    run_alarms();
    rt_hw_timers(raise_intc);
    half_check();
    if (now_s() >= next_vblank) vblank_now();
}
/* for other files: raise an interrupt (hw.c timers, gs.c) / who is running */
void rt_raise_intc_ext(int cause) { raise_intc(cause); }
/* which game thread is running right now (for logs) */
int rt_cur_thread(void) { return cur; }
plat_fiber *rt_cur_fiber(void) { return th[cur].fib; }   /* ipu.c runs its decoder on a fiber of its own */
static void raise_intc(int cause) {
    if (!(intc_mask & (1u << cause))) return;
    int was = in_handler; in_handler = 1;
    run_handlers(intc_h[cause], cause);
    in_handler = was;
}
/* call the handlers of alarms whose time has come (each alarm fires once) */
static void run_alarms(void) {
    static Ctx hc; double t = now_s();
    for (int i = 0; i < 64; i++) if (alarms[i].used && alarms[i].when <= t) {
        alarms[i].used = 0;
        int was = in_handler; in_handler = 1;
        memset(&hc, 0, sizeof hc);
        hc.r[4] = i + 1; hc.r[5] = alarms[i].ticks; hc.r[6] = alarms[i].arg; hc.r[29] = 0x7E000; hc.r[28] = th[cur].gp;
        rt_call(&hc, alarms[i].fn);
        in_handler = was;
    }
}
/* raise a DMA-channel interrupt now (used by the IOP side for SIF0 replies) */
void rt_raise_dmac(int ch) {
    if (!(dmac_mask & (1u << ch))) return;
    int was = in_handler; in_handler = 1;
    run_handlers(dmac_h[ch], ch);
    in_handler = was;
}
u32 rt_loop_pc;
/* debug: count which game loop was running at this poll (for the [state] log lines) */
static void loop_note(void) {
    u32 pc = rt_loop_pc; rt_loop_pc = 0; if (!pc) return;
    for (int i = 0; i < 32; i++) {
        if (loops[i].n && loops[i].pc == pc && loops[i].t == cur) { loops[i].n++; return; }
        if (!loops[i].n) { loops[i].pc = pc; loops[i].t = cur; loops[i].n = 1; return; }
    }
}
/* Called from the game's loops every few thousand passes (RT_POLLAT in rt.h): the only place "interrupts" can happen inside busy game code - IOP replies, finished DMA, alarms, timers, VBlank - and then the scheduler. */
void rt_poll(Ctx *c) {
    loop_note();
    extern int rt_iop_pending(void); extern void rt_iop_deliver(void);
    rt_poll_count = 4096;
    if (in_handler) return;
    if (rt_iop_pending()) rt_iop_deliver();
    { extern void rt_dma_poll(void); rt_dma_poll(); }
    run_alarms();
    rt_hw_timers(raise_intc);
    double t = now_s();
    if (next_vblank == 0) next_vblank = t + VBLANK_PERIOD;
    half_check();
    if (t >= next_vblank) vblank_now();
    /* a timer, alarm or DMA interrupt may have woken a higher-priority thread: switch to it
     * now, like the real EE. This used to wait for the next VBlank, so the movie thread
     * (priority 45) polling the IPU kept the main thread (priority 2) off the CPU for up to
     * a frame each time - the game fell to ~14 fps on movie and 3D-dancer stages. */
    reschedule();
}
/* One VBlank (59.94 a second): count the frame, song-wheel switch, picture out (gs.c), a frame of sound (spu2.c), pad input, then the game's VBlank-start and VBlank-end interrupt handlers. */
static void vblank_now(void) {
    rt_trace("--- vblank");
    /* The intro skip was removed (it hid the intro video and music). Only a test switch is
     * left: DDRX_SKIPTO=seconds fast-forwards that much game time (for automated tests). */
    if (rt_turbo < 0) { const char *u = RT_ENV("DDRX_SKIPTO"); rt_turbo = u != 0;
        if (rt_turbo) { skip_until = atof(u); set_speed(SKIP_SPEED); } }
    if (rt_turbo && (plat_buttons(0) || plat_buttons(1) || rt_now() >= skip_until)) {
        rt_turbo = 0; set_speed(1.0); next_vblank = now_s() + VBLANK_PERIOD;
    }
    double t = now_s();
    next_vblank += VBLANK_PERIOD; if (next_vblank < t) next_vblank = t + VBLANK_PERIOD;
    rt_vblank_count++;
    { extern void rt_wheel_poll(void); rt_wheel_poll(); }   /* extra song wheels: a switch that was asked for (wheels.c) */
    int was = in_handler; in_handler = 1;
    { extern void rt_gs_vblank(void); rt_gs_vblank(); }
    { extern int rt_gs_half_wanted(void); next_half = rt_gs_half_wanted() ? next_vblank - VBLANK_PERIOD / 2 : 0; }   /* (120 fps arrows) */
    { extern void rt_spu2_frame(void); rt_spu2_frame(); }   /* sound for this frame (spu2.c) */
    { extern void rt_pad_vblank(void); rt_pad_vblank(); }
    rt_hw_vblank(1); if (intc_mask & (1 << 2)) run_handlers(intc_h[2], 2);
    rt_hw_vblank(0); if (intc_mask & (1 << 3)) run_handlers(intc_h[3], 3);
    in_handler = was;
}

/* ------------------------------------------------------------ syscalls */
static void ret(Ctx *c, s64 v) { c->r[2] = (u64)v; }

/* An EE kernel call: v1 = the call number (negative = the interrupt-safe version of the same call), a0-a3 the arguments, the answer goes in v0. */
void rt_syscall(Ctx *c, u32 pc) {
    s32 n = (s32)c->r[3]; int num = n < 0 ? -n : n;
    if (!in_handler) { last_sys[cur & 63] = num; last_sys_pc[cur & 63] = (u32)c->r[31]; }   /* return address: who called the syscall stub */
    u32 a0 = (u32)c->r[4], a1 = (u32)c->r[5], a2 = (u32)c->r[6], a3 = (u32)c->r[7];
    switch (num) {
    case 0x02: tlog("SetGsCrt(%d,%d,%d)", a0, a1, a2); return;                       /* SetGsCrt */
    case 0x04: tlog("Exit(%d)", a0); exit(0);
    case 0x10: case 0x12: {                                                          /* AddIntcHandler / AddDmacHandler */
        Handler *L = num == 0x10 ? intc_h[a0 & 15] : dmac_h[a0 & 15];
        for (int i = 0; i < 8; i++) if (!L[i].used) { L[i].used = 1; L[i].fn = a1; L[i].arg = a3; tlog("Add%sHandler(%d) -> %08X", num == 0x10 ? "Intc" : "Dmac", a0, a1); ret(c, i + 1); return; }
        ret(c, -1); return; }
    case 0x11: case 0x13: {                                                          /* RemoveIntcHandler / RemoveDmacHandler */
        Handler *L = num == 0x11 ? intc_h[a0 & 15] : dmac_h[a0 & 15];
        if (a1 >= 1 && a1 <= 8) L[a1 - 1].used = 0;
        ret(c, 0); return; }
    case 0x14: intc_mask |= 1u << a0; tlog("EnableIntc(%d)", a0); ret(c, 1); return;
    case 0x15: intc_mask &= ~(1u << a0); ret(c, 1); return;                          /* DisableIntc */
    case 0x16: { extern void rt_dma_set_mask(int, int); dmac_mask |= 1u << a0; rt_dma_set_mask(a0, 1); tlog("EnableDmac(%d)", a0); ret(c, 1); return; }
    case 0x17: { extern void rt_dma_set_mask(int, int); dmac_mask &= ~(1u << a0); rt_dma_set_mask(a0, 0); ret(c, 1); return; }
    case 0x18: case 0x1e: {                                                          /* SetAlarm(ticks, handler, arg) */
        for (int i = 0; i < 64; i++) if (!alarms[i].used) {
            rt_trace("alarm %u hblanks", a0 & 0xFFFF);
            alarms[i] = (Alarm){ 1, now_s() + (a0 & 0xFFFF) / 15734.0, a1, a2, a0 & 0xFFFF };
            rt_poll_count = 1; ret(c, i + 1); return; }
        ret(c, -1); return; }
    case 0x19: case 0x1f: if (a0 >= 1 && a0 <= 64) alarms[a0 - 1].used = 0; ret(c, 0); return;   /* ReleaseAlarm */
    case 0x20: ret(c, new_thread(a0)); return;                                       /* CreateThread */
    case 0x21: thread_event("delete", (int)a0, (u32)c->r[31]); if (a0 < MAXT) th[a0].state = T_FREE; ret(c, a0); return;            /* DeleteThread */
    case 0x22: tlog("StartThread(%d, %08X)", a0, a1); if (a0 >= MAXT) { ret(c, -1); return; } start_thread(a0, a1); thread_event("start", (int)a0, (u32)c->r[31]); ret(c, a0); reschedule(); return;
    case 0x23: case 0x24: tlog("ExitThread %d", cur); thread_event(num == 0x23 ? "exit" : "exit+delete", cur, (u32)c->r[31]); th[cur].state = num == 0x23 ? T_DORMANT : T_FREE; reschedule(); return;
    case 0x25: case 0x26: thread_event("terminate", (int)a0, (u32)c->r[31]); if (a0 < MAXT) th[a0].state = T_DORMANT; ret(c, a0); return;   /* TerminateThread */
    case 0x29: case 0x2a: {   /* ChangeThreadPriority (thread ids out of range mean "this thread") */ int id = a0 && a0 < MAXT ? (int)a0 : cur; int old = th[id].prio; th[id].prio = a1; ret(c, old); if (num == 0x29) reschedule(); return; }
    case 0x2b: case 0x2c: {                                                          /* RotateThreadReadyQueue(prio) */
        ret(c, a0);
        if (num == 0x2b && th[cur].prio == (int)a0) {
            for (int i = 1; i <= MAXT; i++) { int j = (cur + i) % MAXT;
                if (th[j].state == T_READY && th[j].prio == (int)a0) { th[cur].state = T_READY; th[j].state = T_RUN; int o = cur; cur = j; plat_fiber_switch(th[o].fib, th[j].fib); return; } }
        }
        return; }
    /* ReleaseWaitThread */
    case 0x2d: case 0x2e: if (a0 < MAXT && th[a0].state == T_WAIT) th[a0].state = T_READY; ret(c, a0); if (num == 0x2d) reschedule(); return;
    case 0x2f: ret(c, cur); return;                                                  /* GetThreadId */
    case 0x30: case 0x31: {                                                          /* ReferThreadStatus */
        int id = a0 && a0 < MAXT ? (int)a0 : cur;
        if (a1) { MW32(a1 + 0, th[id].state == T_RUN ? 1 : th[id].state == T_READY ? 2 : th[id].state == T_WAIT ? 4 : 16);
                  MW32(a1 + 4, th[id].entry); MW32(a1 + 8, th[id].stack); MW32(a1 + 12, th[id].stack_size);
                  MW32(a1 + 16, th[id].gp); MW32(a1 + 20, th[id].prio); MW32(a1 + 24, th[id].prio); }
        ret(c, th[id].state); return; }
    case 0x32:                                                                       /* SleepThread */
        if (th[cur].wakeups > 0) { th[cur].wakeups--; ret(c, cur); return; }
        th[cur].state = T_WAIT; th[cur].sleeping = 1; reschedule(); th[cur].sleeping = 0; ret(c, cur); return;
    case 0x33: case 0x34: {                                                          /* WakeupThread */
        Thread *t = &th[a0 < MAXT ? a0 : 0];
        if (t->state == T_WAIT && t->sleeping) t->state = T_READY; else t->wakeups++;
        ret(c, a0); if (num == 0x33) reschedule(); return; }
    case 0x35: case 0x36: { int id = a0 && a0 < MAXT ? (int)a0 : cur; int w = th[id].wakeups; th[id].wakeups = 0; ret(c, w); return; }   /* CancelWakeupThread */
    case 0x37: case 0x38: ret(c, a0); return;                                        /* SuspendThread: not needed by this game, answered "ok" */
    case 0x39: case 0x3a: ret(c, a0); return;                                        /* ResumeThread: the same */
    case 0x3c: {                                                                     /* SetupThread(gp, stack, size, args, root) */
        u32 sp = a1 == 0xFFFFFFFF ? 0x02000000 : a1 + a2;
        th[0].gp = a0; th[0].stack = sp - (a2 ? a2 : 0x20000); th[0].stack_size = a2;
        tlog("SetupThread gp=%08X stack=%08X size=%X -> sp %08X", a0, a1, a2, sp - 0x10);
        ret(c, (s32)(sp - 0x10)); return; }
    /* SetupHeap */
    case 0x3d: heap_end = a1 == 0xFFFFFFFF ? th[0].stack : a0 + a1; tlog("SetupHeap %08X size %X", a0, a1); ret(c, heap_end); return;
    case 0x3e: ret(c, heap_end); return;                                             /* EndOfHeap */
    case 0x40: {                                                                     /* CreateSema(SemaParam*) */
        for (int i = 1; i < MAXS; i++) if (!sem[i].used) {
            sem[i].used = 1; sem[i].count = MR32(a0 + 8); sem[i].max = MR32(a0 + 4);   /* SemaParam: count, max_count, init_count */
            tlog("CreateSema %d count %d max %d", i, sem[i].count, sem[i].max); ret(c, i); return; }
        ret(c, -1); return; }
    case 0x41: sem[a0 & 255].used = 0; ret(c, a0); return;                           /* DeleteSema */
    case 0x42: case 0x43: { rt_trace("signal sema %d (from %s, thread %d)", a0, num == 0x43 ? "interrupt" : "thread", cur);    /* SignalSema */
        Sema *s = &sem[a0 & 255];
        for (int i = 0; i < MAXT; i++) if (th[i].state == T_WAIT && th[i].wait_sema == (int)a0) {
            th[i].state = T_READY; th[i].wait_sema = 0; ret(c, a0); if (num == 0x42) reschedule(); return; }
        s->count++; ret(c, a0); return; }
    case 0x44: {                                                                     /* WaitSema */
        Sema *s = &sem[a0 & 255];
        if (s->count > 0) { s->count--; ret(c, a0); return; }
        rt_trace("thread %d waits sema %d", cur, a0);
        th[cur].state = T_WAIT; th[cur].wait_sema = a0; reschedule(); ret(c, a0); return; }
    /* PollSema: take it if free, else -1 without waiting */
    case 0x45: case 0x46: { Sema *s = &sem[a0 & 255]; if (s->count > 0) { s->count--; ret(c, a0); } else ret(c, -1); return; }
    case 0x47: case 0x48: { Sema *s = &sem[a0 & 255];                                /* ReferSemaStatus */
        if (a1) { MW32(a1, s->count); MW32(a1 + 4, s->max); MW32(a1 + 8, s->max); MW32(a1 + 12, 0); }
        ret(c, a0); return; }
    case 0x64: case 0x68: ret(c, 0); return;                                         /* FlushCache */
    case 0x70: { extern u64 rt_gs_priv_get(int); ret(c, (u32)rt_gs_priv_get(0x101)); return; }   /* GsGetIMR */
    case 0x71: { extern void rt_gs_set_imr(u32); rt_gs_set_imr(a0); ret(c, 0); return; }          /* GsPutIMR */
    case 0x73: ret(c, 0); return;                                                    /* SetVSyncFlag */
    case 0x74: ret(c, 0); return;                                                    /* SetSyscall */
    case 0x76: ret(c, -1); return;                                                   /* SifDmaStat: finished */
    case 0x77: { extern u32 rt_sif_dma(u32, u32); ret(c, rt_sif_dma(a0, a1)); return; }   /* SifSetDma */
    case 0x78: ret(c, 0); return;                                                    /* SifSetDChain */
    /* SifSetReg / SifGetReg */
    case 0x79: case 0x7a: { extern u32 rt_sif_reg(int, u32, u32); ret(c, rt_sif_reg(num == 0x79, a0, a1)); return; }
    case 0x7c: ret(c, 0); return;                                                    /* Deci2Call */
    case 0x7e: ret(c, 0); return;                                                    /* MachineType */
    case 0x7f: ret(c, 0x02000000); return;                                           /* GetMemorySize */
    case 0x5a: ret(c, 0); return;                                                    /* QueryBootMode */
    case 0x5b: ret(c, 0); return;            /* kernel-patch helper used by libkernel start-up; nothing to patch in our C kernel */
    case 0x4a: return;                                                               /* SetOsdConfigParam */
    case 0x4b: if (a0) MW32(a0, 1u << 16); return;   /* GetOsdConfigParam: language = 1 (English), 4:3, RGB */
    case 0x01: case 0x06: case 0x07:
        fprintf(stderr, "[kern] game asked to reset/exec another program (syscall %d)\n", num); exit(0);
    }
    fprintf(stderr, "[kern] unhandled syscall %d (0x%x) at %08X a0=%08X a1=%08X\n", n, num, pc, a0, a1);
    ret(c, 0);
}

/* ------------------------------------------------------------ start */
void rt_kernel_start(Ctx *c) {
    memset(th, 0, sizeof th);
    th[0].state = T_RUN; th[0].prio = 0; th[0].ctx = c; c->thread = 0; th[0].fib = plat_fiber_main();
    cur = 0;
    c->r[29] = 0x01FFFF00; /* crt0 sets the real stack via SetupThread */
}
