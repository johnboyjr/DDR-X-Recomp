/* DDR X recomp runtime - PS2 hardware registers: everything the game reads or writes that
 * isn't RAM lands in rt_hw_read / rt_hw_write here and is handed to the part that models it
 * (timers below; DMA and VIF1 in dma.c; GIF and GS in gs.c; IPU in ipu.c).
 * Every address the game touches is logged once (DDRX_VERBOSE), which is how missing
 * hardware was found. Timers count game time; VBlank sets the INTC and GS status bits.
 * Addresses are the standard EE hardware map. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>

extern int rt_verbose;
u32 rt_hwregs[0x4000];               /* plain storage for 0x10000000-0x1000FFFF (word index) */
#define regs rt_hwregs
static u64 gs_priv[0x200];          /* GS privileged registers: 0x12000000+ at 0x00-0xFF, 0x12001000+ at 0x100-0x1FF */
#define GSI(p) ((((p) >> 4) & 0xFF) | (((p) & 0x1000) ? 0x100 : 0))
#define CSR 0x100      /* 0x12001000 */
#define IMR 0x101      /* 0x12001010 */
#define SIGLBLID 0x108 /* 0x12001080 */
static u32 intc_stat, intc_mask_hw;
static u64 timer_base;
extern u64 rt_vblank_count;

/* ---- log each new address once */
static u8 seen[0x20000];
/* log the first read ("R...") and first write ("W...") of each hardware address, only with DDRX_VERBOSE */
static void note(const char *what, u32 a, u64 v) {
    u32 k = (a >> 2) & 0x1FFFF;
    if (seen[k] & (what[0] == 'W' ? 2 : 1)) return;
    seen[k] |= what[0] == 'W' ? 2 : 1;
    if (rt_verbose) fprintf(stderr, "[hw] %s %08X = %llX\n", what, a, (unsigned long long)v);
}

/* all hardware registers start at 0 */
void rt_hw_init(void) { memset(regs, 0, sizeof regs); }

/* ---- EE timers T0-T3 (0x10000000, 0x10000800, 0x10001000, 0x10001800).
 * COUNT +0, MODE +0x10, COMP +0x20, HOLD +0x30. MODE bits: 0-1 clock (BUSCLK,
 * /16, /256, H-blank), 6 ZRET, 7 CUE (count on), 8 CMPE, 9 OVFE, 10 EQUF, 11 OVFF.
 * Counts follow host time; compare/overflow raise INTC causes 9-12. */
#include "plat.h"
double rt_now(void);                                  /* kernel.c: game time (fast while skipping the intro) */
/* While a timer interrupt is being handled, timer reads see the time the event happened
 * (t_virt), not 'now': we only check timers every 1-2 ms, so a late compare and the wrap after
 * it can be delivered together. The game's alarm code (timer 2, a 16-bit count it extends with
 * overflow interrupts) then read an already-wrapped count before hearing about the wrap,
 * thought time had gone back 114 ms and held its threads (the main loop's DelayThread) that
 * long: the 5-6 frame hitches in songs. */
static double t_virt;
/* the time timers count from: game time, or a fixed moment while one batch of timer events is being worked through */
static double tnow(void) { return t_virt ? t_virt : rt_now(); }
typedef struct { u32 mode, comp, hold; double base_t; double base_c; double next_cmp, next_ovf; int armed; } Timer;
static Timer tm[4];
/* counts per second for a timer's clock choice (mode bits 0-1): bus clock 147.456 MHz, /16, /256, or H-blank 15734 Hz */
static double trate(Timer *t) {
    static const double r[4] = { 147456000.0, 147456000.0 / 16, 147456000.0 / 256, 15734.0 };
    return r[t->mode & 3];
}
double rt_vblank_start(void);                          /* kernel.c */
static u32 tcount(Timer *t, double now) {
    if (!(t->mode & 0x80)) return (u32)t->base_c & 0xFFFF;
    /* Gate on V-blank (GATE bit 2, GATS bit 3) with a reset mode (GATM bits 4-5 = 1..3): the count
     * restarts every frame. DDR X sets T0 = 0xCAF (H-blank clock, reset when V-blank ends) and reads
     * it in its idle loop to tell how far into the frame it is; between checks it pumps the movie /
     * file streamer. Without the reset the count runs on past the game's limit and the streamer only
     * runs once a frame, so the intro movie played at half speed. 22 lines of V-blank (NTSC, assumed). */
    static int gate = -1; if (gate < 0) { const char *e = getenv("DDRX_TGATE"); gate = !(e && *e == '0'); }   /* DDRX_TGATE=0: old ungated count (debug) */
    if (gate && (t->mode & 0x0C) == 0x0C && (t->mode & 0x30) && (t->mode & 3) == 3) {
        double vs = rt_vblank_start(); if (vs <= 0 || now < vs) return (u32)t->base_c & 0xFFFF;
        double c = (now - vs) * 15734.0;
        if ((t->mode & 0x30) == 0x20) { c -= 22; if (c < 0) c += 262; }   /* reset at V-blank end */
        return (u32)c & 0xFFFF;
    }
    double c = t->base_c + (now - t->base_t) * trate(t);
    if ((t->mode & 0x40) && t->comp) c = fmod(c, (double)t->comp + 1);   /* ZRET: back to 0 at compare */
    return (u32)c & 0xFFFF;
}
static void tplan(Timer *t, double now) {            /* when the next compare / overflow happens */
    u32 c = tcount(t, now); double r = trate(t);
    t->base_c = c; t->base_t = now;
    t->next_cmp = t->next_ovf = 1e30;
    if (!(t->mode & 0x80)) return;
    u32 cmp = t->comp & 0xFFFF;
    t->next_cmp = now + (((cmp > c) ? cmp - c : cmp + 0x10000 - c) / r);
    t->next_ovf = now + ((0x10000 - c) / r);
    if (t->armed && !(t->mode & 0x40) && cmp && ((c - cmp) & 0xFFFF) <= 4096) t->next_cmp = now;   /* target already passed: see twrite */
}
/* read a timer register: +0x00 count, +0x10 mode (with the reached / overflow flags), +0x20 compare, +0x30 hold */
static u32 tread(int n, u32 o) {
    Timer *t = &tm[n];
    if (o == 0x10 && (t->mode & 0x80)) {
        /* The flags appear the moment the count gets there, as on the PS2, even if the interrupt
         * is delivered a little later (we check timers every 1-2 ms). The game's alarm code reads
         * OVFF to tell whether a small count has just wrapped; seeing the wrapped count without
         * the flag put its alarms a whole wrap (114 ms on timer 2) out. */
        double now = tnow(); int zret = (t->mode & 0x40) && t->comp;
        if ((t->mode & 0x200) && !zret && now >= t->next_ovf) t->mode |= 0x800;
        if ((t->mode & 0x100) && now >= t->next_cmp) t->mode |= 0x400;
    }
    switch (o) { case 0x00: return tcount(t, tnow()); case 0x10: return t->mode; case 0x20: return t->comp; case 0x30: return t->hold; }
    return 0;
}
/* write a timer register (writing 1 to a flag bit in mode clears it) */
static void twrite(int n, u32 o, u32 v) {
    Timer *t = &tm[n]; double now = tnow();
    switch (o) {
    case 0x00: t->base_c = v & 0xFFFF; t->base_t = now; t->armed = 0; break;
    case 0x10: { u32 c = tcount(t, now); t->mode = (t->mode & 0xC00 & ~(v & 0xC00)) | (v & 0x3FF); t->base_c = c; t->base_t = now; break; }
    case 0x20: {
        /* Late compare. The game's DelayThread / alarm code reads the count, adds a short delay
         * (100 us = ~58 ticks on timer 2) and writes that as the compare value. On a real PS2
         * that takes a few microseconds; here the count follows the host clock, so if the host
         * is slow for a moment between the read and the write, the count has already passed the
         * target. The match then only came after a full 16-bit wrap (~114 ms on timer 2) and the
         * game's main thread sat waiting 5-6 frames: the hitches in songs. Measured (DDR X boot to
         * attract, timer 2): new targets are count + 115 ticks; about 1 in 340 arrived late, by up
         * to ~3000 ticks; others were written in time but the MODE write that follows came late.
         * So a new target is 'armed' until it fires, and if the count is found up to 4096 ticks
         * (7 ms) past an armed target (tplan, after this write or the next MODE write) it fires
         * now. Rewrites of the same value (the handler does that) don't re-arm it. */
        u32 cmp = v & 0xFFFF;
        if (cmp != t->comp) t->armed = cmp != 0;
        t->comp = cmp;
        break; }
    case 0x30: t->hold = v & 0xFFFF; break;
    }
    rt_trace("timer %d write +%02X = %X (mode %X comp %X)", n, o, v, t->mode, t->comp);
    tplan(t, now);
}
/* called from the kernel's interrupt points; returns the next time a timer fires */
double rt_hw_timers(void (*raise)(int cause)) {
    double now = tnow(), next = 1e30;
    for (int n = 0; n < 4; n++) {
        Timer *t = &tm[n];
        /* Count every compare / overflow that happened since the last call, not just one.
         * The game keeps its clock by counting timer 1 overflows (every 65536 BUSCLK
         * cycles = 0.44 ms, measured from its MODE writes). We only get here every
         * 1-2 ms on Windows, so firing once per call lost about half of them and the
         * song timeline ran at half speed against the music. */
        int fires = 0; static u16 kind[4][256]; static double when[4][256];
        double r = trate(t);
        if (t->mode & 0x80) {
            u32 cmp = t->comp & 0xFFFF;
            double per_cmp = ((t->mode & 0x40) && cmp) ? (cmp + 1) / r : 65536.0 / r;
            double per_ovf = 65536.0 / r;
            int ovf_possible = !((t->mode & 0x40) && cmp);      /* ZRET wraps before 0xFFFF */
            while (fires < 256 && (now >= t->next_cmp || (ovf_possible && now >= t->next_ovf))) {
                if (now >= t->next_cmp && (t->next_cmp <= t->next_ovf || !ovf_possible)) {
                    if (t->armed && !(t->mode & 0x40)) {   /* armed target reached (on time or late): next match after the wrap */
                        t->armed = 0; u32 d = (cmp - tcount(t, now)) & 0xFFFF; if (!d) d = 0x10000;
                        if (t->mode & 0x100) { when[n][fires] = t->next_cmp < now ? t->next_cmp : now; kind[n][fires++] = 0x400; }
                        t->next_cmp = now + d / r; continue;
                    }
                    if (t->mode & 0x100) { when[n][fires] = t->next_cmp; kind[n][fires++] = 0x400; }
                    else if (!(t->mode & 0x200) || !ovf_possible) { t->next_cmp = now + per_cmp; break; }
                    t->next_cmp += per_cmp;
                } else {
                    if (t->mode & 0x200) { when[n][fires] = t->next_ovf; kind[n][fires++] = 0x800; }
                    else if (!(t->mode & 0x100)) { t->next_ovf = now + per_ovf; break; }
                    t->next_ovf += per_ovf;
                }
            }
            if (fires >= 256) tplan(t, now);                     /* too far behind: resync */
        }
        for (int i = 0; i < fires; i++) {
            intc_stat |= 1u << (9 + n);
            t->mode |= kind[n][i];                              /* EQUF / OVFF: the handler clears it each time */
            if (n != 1) rt_trace("timer %d fires (mode %X comp %X, %d of %d)", n, t->mode, t->comp, i + 1, fires);
            if (n != 1) { t_virt = when[n][i] + 0.5 / trate(t); if (t_virt < t->base_t) t_virt = t->base_t; if (t_virt > now) t_virt = now; }   /* the handler sees the count at the event, never before the last write (timer 1, the clock: as is) */
            raise(9 + n);
            t_virt = 0;
        }
        if ((t->mode & 0x100) && t->next_cmp < next) next = t->next_cmp;
        if ((t->mode & 0x200) && t->next_ovf < next) next = t->next_ovf;
    }
    return next;
}

/* a GS privileged register by its index (GSI above), for kernel.c and gs.c */
u64 rt_gs_priv_get(int i) { return gs_priv[i & 0x1FF]; }
void rt_gs_priv_set(int i, u64 v) { gs_priv[i & 0x1FF] = v; }   /* gs.c replay test tool */
/* GS events from gs.c (SIGNAL / FINISH / LABEL registers) and VSync.
 * CSR bits 0 SIGNAL 1 FINISH 2 HSINT 3 VSINT; IMR bits 8-12 mask them (SIG, FINISH, HS, VS, EDW).
 * An unmasked event raises INTC cause 0 (GS). */
void rt_raise_intc_ext(int cause);
/* a GS event (CSR bit: 0 SIGNAL, 1 FINISH, 3 VSYNC): set the flag and, unless masked in IMR, raise the GS interrupt (INTC 0) */
static void gs_event(int bit) {
    gs_priv[CSR] |= 1u << bit;
    if (!((gs_priv[IMR] >> (8 + bit)) & 1)) rt_raise_intc_ext(0);
}
/* SIGNAL/LABEL: IDMSK bits set = bits taken from ID (as the game's label counters show) */
void rt_gs_signal(u32 id, u32 msk) { u32 s = (u32)gs_priv[SIGLBLID]; s = (s & ~msk) | (id & msk); gs_priv[SIGLBLID] = (gs_priv[SIGLBLID] & ~0xFFFFFFFFull) | s; gs_event(0); }
/* gs.c: the game's FINISH / LABEL / interrupt-mask writes */
void rt_gs_finish(void) { gs_event(1); }
/* GS SIGNAL/LABEL bits and the interrupt mask, poked from the GIF side (gs.c) */
void rt_gs_label(u32 id, u32 msk) { u32 l = (u32)(gs_priv[SIGLBLID] >> 32); l = (l & ~msk) | (id & msk); gs_priv[SIGLBLID] = (gs_priv[SIGLBLID] & 0xFFFFFFFFull) | ((u64)l << 32); }
void rt_gs_set_imr(u32 v) { gs_priv[IMR] = v; }
/* kernel.c, twice per frame: VBlank start sets INTC bit 2 and the GS VSYNC flag and flips the field bit; VBlank end sets INTC bit 3 */
void rt_hw_vblank(int start) {
    intc_stat |= start ? (1 << 2) : (1 << 3);
    if (start) gs_event(3);                           /* GS CSR VSINT */
    if (start) gs_priv[CSR] ^= 1u << 13;              /* GS CSR FIELD toggles each field */
}

/* a read from a hardware address (everything that isn't RAM): timers, IPU, GIF, DMA, interrupt status, GS; unknown ones read back what was last written */
u32 rt_hw_read(u32 a, int size) {
    u32 p = a & 0x1FFFFFFF;
    u32 v = 0;
    if (p >= 0x10000000 && p < 0x10010000) {
        u32 o = p & 0xFFFF;
        switch (o & ~3u) {
        case 0xF000: v = intc_stat; break;                      /* INTC_STAT */
        case 0x2000: case 0x2004: case 0x2010: case 0x2020: case 0x2030: case 0x2034:
        case 0x7000: case 0x7004: case 0x7008: case 0x700C: { extern u32 rt_ipu_read(u32); v = rt_ipu_read(o & ~3u); break; }   /* IPU */
        case 0xF010: v = intc_mask_hw; break;                   /* INTC_MASK */
        case 0x0000: case 0x0010: case 0x0020: case 0x0030: v = tread(0, o & 0xF0); break;   /* timers */
        case 0x0800: case 0x0810: case 0x0820: case 0x0830: v = tread(1, o & 0xF0); break;
        case 0x1000: case 0x1010: case 0x1020: case 0x1030: v = tread(2, o & 0xF0); break;
        case 0x1800: case 0x1810: case 0x1820: case 0x1830: v = tread(3, o & 0xF0); break;
        case 0xF200: case 0xF210: case 0xF220: case 0xF230: case 0xF240: case 0xF260:
            v = regs[o >> 2]; break;                            /* SIF registers */
        default:
            v = regs[o >> 2];
            /* DMA channel CHCR: STR (0x100) stays set until dma.c has run the transfer */
            if ((o & 0xFF) == 0 && o >= 0x8000 && o < 0xE000) { extern u32 rt_dma_chcr_read(u32 o, u32 v); v = rt_dma_chcr_read(o, v); }
            if (o == 0xE010) { extern u32 rt_dma_dstat(void); v = rt_dma_dstat(); }
        }
        note("R", a, v);
        return size == 4 ? v : (v >> ((a & 3) * 8)) & (size == 1 ? 0xFF : 0xFFFF);
    }
    if (p >= 0x12000000 && p < 0x12002000) {                    /* GS privileged */
        u64 x = gs_priv[GSI(p)];
        if ((p & 0x1FF0) == 0x1000) x = (x & ~0xFFull) | 0x1B; /* CSR: FIFO empty, revision */
        note("R", a, x);
        return (u32)(x >> ((p & 4) * 8));
    }
    note("R?", a, 0);
    return 0;
}
/* 64-bit read (the GS privileged registers are 64 bits wide) */
u64 rt_hw_read64(u32 a) {
    u32 p = a & 0x1FFFFFFF;
    if (p >= 0x12000000 && p < 0x12002000) return gs_priv[GSI(p)];
    return rt_hw_read(a, 4) | ((u64)rt_hw_read(a + 4, 4) << 32);
}

/* a write to a hardware address: passed on to the timer, IPU, GIF, VIF, DMA or GS code, or just stored */
void rt_hw_write(u32 a, u64 v, int size) {
    u32 p = a & 0x1FFFFFFF;
    if (p >= 0x10000000 && p < 0x10010000) {
        u32 o = p & 0xFFFF;
        note("W", a, v);
        if (o >= 0x2000 && o < 0x2040 && RT_ENV("DDRX_IPULOG")) { static int k; if (k++ < 3000) fprintf(stderr, "[ipu] W %04X = %016llX (%d)\n", o, (unsigned long long)v, size); }
        if ((o >= 0x2000 && o < 0x2040) || (o >= 0x7010 && o < 0x7020)) { extern void rt_ipu_write(u32, u64, int); rt_ipu_write(o, v, size); return; }   /* IPU */
        if (o == 0xF000) { intc_stat &= ~(u32)v; return; }       /* write 1 to clear */
        if (o == 0xF010) { intc_mask_hw ^= (u32)v; return; }     /* write 1 to toggle */
        if (o == 0xE010) { extern void rt_dma_dstat_write(u32); rt_dma_dstat_write((u32)v); return; }  /* D_STAT */
        if (o < 0x2000 && (o & 0x7CF) < 0x40) { twrite(o >> 11, o & 0xF0, (u32)v); return; }   /* timers */
        if (o == 0xB400 && RT_ENV("DDRX_IPULOG")) { static int k; if (k++ < 80) fprintf(stderr, "[ipu] ch4 CHCR write %08X (MADR %08X QWC %X)\n", (u32)v, regs[0xB410 >> 2], regs[0xB420 >> 2]); }
        if (size == 8) { regs[o >> 2] = (u32)v; regs[(o >> 2) + 1] = (u32)(v >> 32); return; }
        if (size == 4) regs[o >> 2] = (u32)v;
        else { u32 sh = (a & 3) * 8, m = (size == 1 ? 0xFF : 0xFFFF) << sh; regs[o >> 2] = (regs[o >> 2] & ~m) | (((u32)v << sh) & m); }
        if ((o & 0xFF) == 0 && o >= 0x8000 && o < 0xE000 && (v & 0x100)) {
            extern void rt_dma_start(int ch_base);
            rt_dma_start(o);
        }
        if ((o == 0xB000 || o == 0xB400) && !(v & 0x100)) {     /* fromIPU / toIPU stopped by the game */
            extern void rt_dma_stop(int ch_base); rt_dma_stop(o);
        }
        return;
    }
    if (p >= 0x12000000 && p < 0x12002000) {
        note("W", a, v);
        u32 i = GSI(p);
        if ((p & 0x1FF0) == 0x1000) { gs_priv[i] &= ~(v & 0xF); return; }  /* CSR: write 1 clears events */
        if (size == 8) gs_priv[i] = v;
        else if (p & 4) gs_priv[i] = (gs_priv[i] & 0xFFFFFFFFull) | (v << 32);
        else gs_priv[i] = (gs_priv[i] & ~0xFFFFFFFFull) | (u32)v;
        return;
    }
    note("W?", a, v);
}

/* DMA lives in dma.c */
/* SIF (EE <-> IOP) lives in iop.c */
