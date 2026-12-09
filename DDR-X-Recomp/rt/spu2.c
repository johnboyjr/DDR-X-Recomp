/* DDR X recomp runtime - SPU2 sound chip model + the libsd calls the sound driver makes.
 *
 * The game's own sound driver (run by iopcpu.c) calls Sony's libsd. Here libsd is done
 * in C, on top of a model of the SPU2: 2 cores x 24 voices playing PS ADPCM from 2 MB
 * of sound RAM, with ADSR envelopes, pitch, per-voice volume and the cores' "sound data
 * input" (AutoDMA), which is how the music is streamed.
 *
 * libsd import numbers, matched by how the driver calls them (call-site arguments):
 *   4 Init  5 SetParam  6 GetParam  7 SetSwitch  8 GetSwitch  9 SetAddr  10 GetAddr
 *   11 SetCoreAttr  13 Note2Pitch  17 VoiceTrans  18 BlockTrans  19 VoiceTransStatus
 *   20 BlockTransStatus  23 SetEffectAttr  25 ClearEffectWorkArea  26 SetTransIntrHandler
 *   28 GetTransIntrHandlerArgument  30 StopTrans
 * Register ids (entry >> 8): voice 0 VOLL 1 VOLR 2 PITCH 3 ADSR1 4 ADSR2 5 ENVX 6 VOLXL
 *   7 VOLXR; core 8 MMIX 9 MVOLL 10 MVOLR 11 EVOLL 12 EVOLR 13 AVOLL 14 AVOLR 15 BVOLL
 *   16 BVOLR; switches 0x13 PMON 0x14 NON 0x15 KON 0x16 KOFF 0x17 ENDX 0x18 VMIXL
 *   0x19 VMIXEL 0x1A VMIXR 0x1B VMIXER; addresses 0x1C ESA 0x1D EEA 0x1E TSA 0x1F IRQA
 *   0x20 SSA 0x21 LSAX 0x22 NAX. Entry low bits: bit 0 core, bits 1-5 voice.
 * ADPCM / ADSR / volume rules: the PS1/PS2 SPU behaviour as publicly documented
 * (psx-spx). Reverb: see "reverb" below. Not modelled (not used by DDR X): pitch
 * modulation, noise, volume sweeps (a sweeping volume is played at its last fixed
 * level), IRQ address. Interpolation is linear (the real chip uses a 4-tap gaussian).
 */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#ifdef _MSC_VER
#include <intrin.h>                                       /* _BitScanForward (low_bit) */
#endif
/* PC options menu (plat_win32.c, Tab): 1 on, 0 off, -1 = not chosen there (then DDRX_REVERB / DDRX_LIMITER decide) */
int rt_opt_reverb = -1, rt_opt_limiter = -1;

extern int rt_verbose;
u8 *rt_iopcpu_mem(u32 a);
void rt_iopcpu_advance(u32 clocks);
void rt_iopcpu_intr(u32 fn, u32 a0, u32 a1);
int  rt_iopcpu_loaded(void);
void plat_audio_push(const int16_t *stereo, int frames);
int  plat_audio_queued(void);

static u8 sram[0x200000];                       /* sound RAM, byte addressed */
static inline s16 SR16(u32 a) { s16 v; memcpy(&v, sram + (a & 0x1FFFFE), 2); return v; }

enum { ATTACK, DECAY, SUSTAIN, RELEASE, OFF };
typedef struct {
    u16 voll, volr, pitch, adsr1, adsr2;
    u32 ssa, lsa, nax; int lsa_set;
    int phase; s32 env; int env_wait;
    u32 counter;                                 /* 4.12 fixed sample position inside the block */
    s16 buf[28]; int bufpos; s16 h1, h2;         /* decoded block, ADPCM history */
    s16 prev, cur;                               /* for interpolation */
    int on;
    int stop_after;                              /* one-shot sample: stop once the block now playing is done */
} Voice;
typedef struct {
    Voice v[24];
    u32 vmixl, vmixr, endx, vmixel, vmixer;          /* vmixel/r: voices sent to the reverb */
    u16 mmix, mvoll, mvolr, avoll, avolr, bvoll, bvolr, evoll, evolr;
    /* reverb (effect) state */
    int fx_on, fx_mode; s32 rv[32]; u32 rv_esa, rv_n, rv_pos; s32 rin_l, rin_r; int rph; s32 rout_l, rout_r, rprev_l, rprev_r;
    u32 esa, eea, tsa, irqa, esa_end;                     /* esa_end: byte after the reverb work area (EEA + 1) */
    /* AutoDMA (BlockTrans loop) */
    int adma_on; u32 adma_addr, adma_size, adma_pos;
    u32 intr_fn, intr_arg;
    int vtrans_done;
    u32 active;                                  /* voices that may be playing (bit per voice): every voice not OFF has its bit (key_on sets it; all are set at start and reset, when every voice is in ATTACK); the mixer clears a bit once its voice is OFF - so it mixes exactly the voices it did before */
} Core;
/* the lowest set bit's number (voices are mixed in their own order, 0 to 23) */
/* The phone test in a song (rt.c) adds a click to the game's own sound: it goes through the
 * same queue and sound card as the music, so the video shows where the game's sound really
 * comes out. 30 ms of a 1 kHz tone, as the menu's camera test (calibrate looks for that). */
#define CLICK_LEN 1440
static int click_left;                                   /* samples of the click still to add (0 = none) */
void rt_spu_click(void) { click_left = CLICK_LEN; }
static int low_bit(u32 m) {
#ifdef _MSC_VER
    unsigned long i; _BitScanForward(&i, m); return (int)i;
#else
    return __builtin_ctz(m);
#endif
}
static Core core[2] = { { .active = 0xFFFFFF }, { .active = 0xFFFFFF } };   /* (every voice starts on the mixer's list: a voice never keyed on is in ATTACK (0), and the mixer always visited those until they went OFF) */

/* ------------------------------------------------------------ ADPCM */
static const int f0[5] = { 0, 60, 115, 98, 122 }, f1[5] = { 0, 0, -52, -55, -60 };
/* decode the next 16-byte ADPCM block of a voice into 28 samples (byte 0: shift and filter, byte 1: loop flags), and follow the loop / end flags */
static void decode_block(Core *c, int vi, Voice *v) {
    u32 a = v->nax & 0x1FFFF0;
    u8 hdr = sram[a], flags = sram[a + 1];
    int shift = hdr & 15, filt = (hdr >> 4) & 7;
    if (shift > 12) shift = 9; if (filt > 4) filt = 4;
    if ((flags & 4) && !v->lsa_set) v->lsa = a;                  /* loop start mark */
    for (int i = 0; i < 28; i++) {
        int nib = (sram[a + 2 + i / 2] >> ((i & 1) * 4)) & 15;
        s32 s = (s32)(s16)(nib << 12) >> shift;
        s += (v->h1 * f0[filt] + v->h2 * f1[filt] + 32) >> 6;
        if (s > 32767) s = 32767; if (s < -32768) s = -32768;
        v->h2 = v->h1; v->h1 = s; v->buf[i] = s;
    }
    v->bufpos = 0;
    /* where the next block comes from */
    if (flags & 1) {                                             /* loop end */
        c->endx |= 1u << vi;
        if (flags & 2) v->nax = v->lsa;                          /* repeat */
        else { v->nax = a + 16; v->stop_after = 1; }             /* one-shot: ends after this block has played (it used to be cut off: 28 samples lost) */
    } else v->nax = a + 16;
}
/* the voice's next decoded sample, decoding a new block when the 28 are used up */
static s16 next_sample(Core *c, int vi, Voice *v) {
    if (v->bufpos >= 28) {
        if (v->stop_after) { v->stop_after = 0; v->phase = OFF; v->env = 0; v->on = 0; return 0; }
        decode_block(c, vi, v);
    }
    return v->buf[v->bufpos++];
}

/* ------------------------------------------------------------ ADSR (psx-spx rules) */
static void env_step(Voice *v, int rate, int decrease, int expo) {
    if (v->env_wait > 0) { v->env_wait--; return; }
    int shift = rate >> 2;
    s32 step = decrease ? -8 + (rate & 3) : 7 - (rate & 3);
    int cycles = 1;
    if (shift < 11) step <<= (11 - shift); else cycles = 1 << (shift - 11);
    if (expo && !decrease && v->env > 0x6000) cycles *= 4;
    if (expo && decrease) step = step * v->env >> 15;
    v->env += step;
    if (v->env < 0) v->env = 0; if (v->env > 0x7FFF) v->env = 0x7FFF;
    v->env_wait = cycles - 1;
}
/* one step of a voice's volume envelope: attack, decay, sustain, release (rates from its ADSR registers) */
static void env_tick(Voice *v) {
    switch (v->phase) {
    case ATTACK:
        env_step(v, (v->adsr1 >> 8) & 0x7F, 0, v->adsr1 >> 15);
        if (v->env >= 0x7FFF) { v->phase = DECAY; v->env_wait = 0; }
        break;
    case DECAY: {
        env_step(v, ((v->adsr1 >> 4) & 15) * 4, 1, 1);
        s32 sl = ((v->adsr1 & 15) + 1) * 0x800;
        if (v->env <= sl) { v->phase = SUSTAIN; v->env_wait = 0; }
        break; }
    case SUSTAIN:
        env_step(v, (v->adsr2 >> 6) & 0x7F, (v->adsr2 >> 14) & 1, v->adsr2 >> 15);
        break;
    case RELEASE:
        env_step(v, (v->adsr2 & 31) * 4, 1, (v->adsr2 >> 5) & 1);
        if (v->env <= 0) { v->phase = OFF; v->on = 0; }
        break;
    }
}

/* fixed volume register -> -0x8000..0x7FFF; a sweeping one: assumed full (see top) */
static s32 fixvol(u16 r) { return (r & 0x8000) ? 0x7FFF : (s32)(s16)(r << 1); }

/* start a voice from its start address with a fresh decoder and envelope */
static void key_on(Core *c, int vi) {
    Voice *v = &c->v[vi];
    v->nax = v->ssa; v->lsa_set = 0; v->bufpos = 28; v->h1 = v->h2 = 0; v->counter = 0;
    v->prev = v->cur = 0; v->phase = ATTACK; v->env = 0; v->env_wait = 0; v->on = 1; v->stop_after = 0;
    c->active |= 1u << vi;                       /* (the only place a voice starts: the mixer looks at it from now on) */
    c->endx &= ~(1u << vi);
}

/* ------------------------------------------------------------ reverb
 * The SPU2's reverb, as documented for the PS1 SPU (psx-spx "SPU Reverb Formula"): a work
 * area at the top of sound RAM holds the delay lines; every other sample (24 kHz) it runs
 * same-side and cross reflections (IIR), four combs and two all-pass filters.
 * The presets (Room, Studio A/B/C, Hall, Space, Echo, Delay, Pipe) are Sony's data: they are
 * read from LIBSD.IRX on the player's own disc at start-up, never shipped. Their place in
 * the file is found by shape: nine 68-byte records (two zero words, 32 register values, the
 * last two 0x8000), and a pair of 10-entry tables (work-area start and size, in 8-byte units,
 * start + size = 0x10000). The PS2 libsd writes each address value times 4 (16-bit units):
 * checked against the SPU2 registers in a PCSX2 save state of this game.
 * Register order: dAPF1 dAPF2 vIIR vCOMB1-4 vWALL vAPF1 vAPF2 mLSAME mRSAME mLCOMB1 mRCOMB1
 * mLCOMB2 mRCOMB2 dLSAME dRSAME mLDIFF mRDIFF mLCOMB3 mRCOMB3 mLCOMB4 mRCOMB4 dLDIFF dRDIFF
 * mLAPF1 mRAPF1 mLAPF2 mRAPF2 vLIN vRIN.
 * Not done: the Echo / Delay modes' delay and feedback settings (DDR X uses Studio B). */
int rt_cdvd_find(const char *path, u32 *lsn, u32 *size);
int rt_cdvd_read(u32 lsn, u32 count, u8 *dst);
static u16 rv_preset[10][32]; static u32 rv_size[10]; static int rv_ok = -1;
/* reverb settings: the tables for the 10 reverb types are read from the game's own LIBSD.IRX on the disc (not shipped); without it reverb stays off */
static void rv_load(void) {
    if (rv_ok >= 0) return; rv_ok = 0;
    u32 lsn, sz; if (!rt_cdvd_find("IRX/LIBSD.IRX", &lsn, &sz) || sz > 0x40000) { fprintf(stderr, "[spu2] reverb: LIBSD.IRX not found on the disc, reverb off\n"); return; }
    u8 *b = malloc((sz + 2047) & ~2047u); if (!b) return;
    rt_cdvd_read(lsn, (sz + 2047) / 2048, b);
    int got = 0;
    for (u32 p = 0; p + 9 * 68 <= sz && !got; p += 2) {
        int ok = 1;
        for (int r = 0; r < 9 && ok; r++) { u8 *q = b + p + r * 68; u16 e1, e2; u32 z; memcpy(&z, q, 4); memcpy(&e1, q + 64, 2); memcpy(&e2, q + 66, 2);
                                             ok = z == 0 && e1 == 0x8000 && e2 == 0x8000; }
        if (ok) { for (int r = 0; r < 9; r++) memcpy(rv_preset[r + 1], b + p + r * 68 + 4, 64); got = 1; }
    }
    int got2 = 0;
    for (u32 p = 0; p + 80 <= sz && !got2; p += 4) {
        u32 st[10], si[10]; memcpy(st, b + p, 40); memcpy(si, b + p + 40, 40); int ok = si[0] != 0;
        for (int i = 0; i < 10 && ok; i++) ok = si[i] && si[i] < 0x10000 && st[i] + si[i] == 0x10000;
        if (ok) { for (int i = 0; i < 10; i++) rv_size[i] = si[i] * 8; got2 = 1; }
    }
    free(b);
    rv_ok = got && got2;
    fprintf(stderr, rv_ok ? "[spu2] reverb presets read from the disc (LIBSD.IRX)\n" : "[spu2] reverb: presets not found in LIBSD.IRX, reverb off\n");
}
/* SdSetEffectAttr: pick a reverb type and set up its work area in sound memory */
static void set_effect(Core *c, u32 mode, int clear, u16 dl, u16 dr) {
    rv_load();
    c->fx_mode = 0; c->rv_n = 0;
    if (!rv_ok || mode == 0 || mode > 9) return;
    if (mode == 7 || mode == 8) { static int k; if (!k++) fprintf(stderr, "[spu2] reverb mode %u: delay/feedback not modelled\n", mode); }
    u32 sz = rv_size[mode]; if (!c->esa_end || sz > c->esa_end) return;
    for (int i = 0; i < 32; i++) c->rv[i] = ((i >= 2 && i < 10) || i >= 30) ? (s32)(s16)rv_preset[mode][i] : (s32)rv_preset[mode][i] * 4;   /* volumes signed; addresses x4 */
    c->rv_esa = c->esa_end - sz; c->rv_n = sz / 2; c->rv_pos = 0;
    c->rin_l = c->rin_r = 0; c->rph = 0; c->rout_l = c->rout_r = c->rprev_l = c->rprev_r = 0;
    if (clear) memset(sram + c->rv_esa, 0, sz);
    c->evoll = dl; c->evolr = dr; c->fx_mode = mode;               /* libsd: depth = effect output volume */
}
/* clamp to the 16-bit sample range */
static inline s32 sat16(s32 x) { return x > 32767 ? 32767 : x < -32768 ? -32768 : x; }
/* a sample in the reverb work area, "off" samples from the current position (it is a ring) */
static inline s16 *RA(Core *c, s32 off) {
    s32 i = (s32)((c->rv_pos + (u32)(off % (s32)c->rv_n) + c->rv_n) % c->rv_n);
    return (s16 *)(sram + ((c->rv_esa + (u32)i * 2) & 0x1FFFFE));
}
/* one reverb step (runs at 24 kHz, every other sample): the SPU2's standard reverb - same-side and cross reflections, comb filters, two all-pass filters */
static void reverb_tick(Core *c, s32 inl, s32 inr, s32 *ol, s32 *or_) {
    s32 *R = c->rv;
    enum { dAPF1, dAPF2, vIIR, vC1, vC2, vC3, vC4, vWALL, vAPF1, vAPF2, mLSAME, mRSAME, mLC1, mRC1, mLC2, mRC2, dLSAME, dRSAME,
           mLDIFF, mRDIFF, mLC3, mRC3, mLC4, mRC4, dLDIFF, dRDIFF, mLAPF1, mRAPF1, mLAPF2, mRAPF2, vLIN, vRIN };
    #define RD(o) ((s32)*RA(c, (s32)(o)))
    #define WR(o, v) (*RA(c, (s32)(o)) = (s16)sat16(v))
    #define M(a, b) ((a) * (b) >> 15)
    s32 Lin = M(sat16(inl), R[vLIN]), Rin = M(sat16(inr), R[vRIN]);
    WR(R[mLSAME], M(Lin + M(RD(R[dLSAME]), R[vWALL]) - RD(R[mLSAME] - 1), R[vIIR]) + RD(R[mLSAME] - 1));
    WR(R[mRSAME], M(Rin + M(RD(R[dRSAME]), R[vWALL]) - RD(R[mRSAME] - 1), R[vIIR]) + RD(R[mRSAME] - 1));
    WR(R[mLDIFF], M(Lin + M(RD(R[dRDIFF]), R[vWALL]) - RD(R[mLDIFF] - 1), R[vIIR]) + RD(R[mLDIFF] - 1));
    WR(R[mRDIFF], M(Rin + M(RD(R[dLDIFF]), R[vWALL]) - RD(R[mRDIFF] - 1), R[vIIR]) + RD(R[mRDIFF] - 1));
    s32 L = M(R[vC1], RD(R[mLC1])) + M(R[vC2], RD(R[mLC2])) + M(R[vC3], RD(R[mLC3])) + M(R[vC4], RD(R[mLC4]));
    s32 Rr = M(R[vC1], RD(R[mRC1])) + M(R[vC2], RD(R[mRC2])) + M(R[vC3], RD(R[mRC3])) + M(R[vC4], RD(R[mRC4]));
    s32 t;
    t = RD(R[mLAPF1] - R[dAPF1]); L = sat16(L - M(R[vAPF1], t)); WR(R[mLAPF1], L); L = M(L, R[vAPF1]) + t;
    t = RD(R[mRAPF1] - R[dAPF1]); Rr = sat16(Rr - M(R[vAPF1], t)); WR(R[mRAPF1], Rr); Rr = M(Rr, R[vAPF1]) + t;
    t = RD(R[mLAPF2] - R[dAPF2]); L = sat16(L - M(R[vAPF2], t)); WR(R[mLAPF2], L); L = M(L, R[vAPF2]) + t;
    t = RD(R[mRAPF2] - R[dAPF2]); Rr = sat16(Rr - M(R[vAPF2], t)); WR(R[mRAPF2], Rr); Rr = M(Rr, R[vAPF2]) + t;
    #undef RD
    #undef WR
    #undef M
    c->rv_pos = (c->rv_pos + 1) % c->rv_n;
    *ol = sat16(L); *or_ = sat16(Rr);
}
/* 48 kHz in and out: pairs of input samples are averaged into one 24 kHz reverb step, and the
 * output is interpolated back up. */
static void reverb_sample(Core *c, s32 wl, s32 wr, s32 *ol, s32 *or_) {
    c->rin_l += wl; c->rin_r += wr;
    if (c->rph ^= 1) { *ol = (c->rprev_l + c->rout_l) / 2; *or_ = (c->rprev_r + c->rout_r) / 2; return; }
    c->rprev_l = c->rout_l; c->rprev_r = c->rout_r;
    reverb_tick(c, c->rin_l / 2, c->rin_r / 2, &c->rout_l, &c->rout_r);
    c->rin_l = c->rin_r = 0;
    *ol = c->rout_l; *or_ = c->rout_r;
}

/* ------------------------------------------------------------ mixing */
double rt_snd_part[4];                                   /* stall log: seconds in the game's IOP sound driver [0], its sound-data interrupt [1], the sound card [2]; samples made [3] */
static void mix_one(s32 *L, s32 *R) {
    s32 outl = 0, outr = 0;
    for (int ci = 0; ci < 2; ci++) {
        Core *c = &core[ci];
        s32 cl = 0, cr = 0, wl = 0, wr = 0;
        /* Only the voices that may be playing are visited, in the same order as before (changed
         * after a code review: all 24 per core were looked at every sample, 2.3 million looks a
         * second, with usually 1-3 playing). A voice that has stopped (OFF: its release has run
         * out, or a one-shot ended) leaves the list here; key_on puts it back. */
        for (u32 m = c->active; m; m &= m - 1) {
            int vi = low_bit(m);
            Voice *v = &c->v[vi];
            if (v->phase == OFF) { c->active &= ~(1u << vi); continue; }
            u32 p = v->pitch > 0x3FFF ? 0x3FFF : v->pitch;
            v->counter += p;
            while (v->counter >= 0x1000) { v->counter -= 0x1000; v->prev = v->cur; v->cur = next_sample(c, vi, v); }
            s32 s = v->prev + (((v->cur - v->prev) * (s32)v->counter) >> 12);
            env_tick(v);
            s = s * v->env >> 15;
            s32 sl = s * fixvol(v->voll) >> 15, sr = s * fixvol(v->volr) >> 15;
            if (c->vmixl & (1u << vi)) cl += sl;
            if (c->vmixr & (1u << vi)) cr += sr;
            if (c->vmixel & (1u << vi)) wl += sl;          /* to the reverb */
            if (c->vmixer & (1u << vi)) wr += sr;
        }
        static int rvoff = -1; if (rvoff < 0) { const char *e = getenv("DDRX_REVERB"); rvoff = e && *e == '0'; }   /* DDRX_REVERB=0: no reverb */
        if (c->fx_on && c->fx_mode && c->rv_n && (rt_opt_reverb >= 0 ? rt_opt_reverb : !rvoff)) {   /* the PC options menu's choice, if made */           /* MMIX bits 9/8: voices into the reverb (left/right) */
            if (!(c->mmix & 0x200)) wl = 0; if (!(c->mmix & 0x100)) wr = 0;
            s32 ol, or_; reverb_sample(c, wl, wr, &ol, &or_);
            cl += ol * (s32)(s16)c->evoll >> 15; cr += or_ * (s32)(s16)c->evolr >> 15;   /* EVOL is a plain signed volume (8000h = 1.0), not the 15-bit kind the voice and master volumes use */
        }
        /* sound data input (AutoDMA): 512-byte blocks, left 256 samples then right 256 */
        if (c->adma_on) {
            u32 half = c->adma_pos / 1024, inb = c->adma_pos % 1024 / 2;   /* sample index in the half */
            u8 *m = rt_iopcpu_mem(c->adma_addr + half * 1024);
            s16 l, r; memcpy(&l, m + inb * 2, 2); memcpy(&r, m + 512 + inb * 2, 2);
            s32 bl = c->bvoll ? fixvol(c->bvoll) : 0x7FFF, br = c->bvolr ? fixvol(c->bvolr) : 0x7FFF;
            cl += l * bl >> 15; cr += r * br >> 15;
            c->adma_pos += 2;
            if (c->adma_pos % 1024 == 0) {                         /* a half has been played */
                if (c->adma_pos >= c->adma_size) c->adma_pos = 0;
                { double p0 = rt_prof_now(); rt_iopcpu_intr(c->intr_fn, ci, c->intr_arg); rt_snd_part[1] += rt_prof_now() - p0; }
            }
        }
        s32 mvl = fixvol(c->mvoll), mvr = fixvol(c->mvolr);     /* master volume; 0 is silence (it used to be played at full). The game sets both cores to 3FFF at start-up. */
        outl += cl * mvl >> 15; outr += cr * mvr >> 15;
    }
    *L = outl; *R = outr;
}

/* Limiter (ours, not the PS2's): the game's loudest moments (the stage-start jingle at almost
 * full volume with the announcer on top) add up past the 16-bit range, and the real chip just
 * clips them. Here the mix is turned down smoothly for those moments instead: it looks 64
 * samples (1.3 ms) ahead, drops the gain before a peak arrives and lets it recover over about
 * 0.2 s. Anything quieter than the limit passes unchanged. DDRX_LIMITER=0: clip like the PS2. */
static void limit(s32 *l, s32 *r) {
    enum { LA = 64 }; static s32 dl[LA], dr[LA], pk[LA]; static int pos, off = -1; static float g = 1.0f;
    if (off < 0) { const char *e = getenv("DDRX_LIMITER"); off = e && *e == '0'; }
    if (rt_opt_limiter >= 0 ? !rt_opt_limiter : off) return;   /* the PC options menu's choice, if made */
    s32 a = abs(*l) > abs(*r) ? abs(*l) : abs(*r);
    s32 ol = dl[pos], or_ = dr[pos];
    dl[pos] = *l; dr[pos] = *r; pk[pos] = a; pos = (pos + 1) % LA;
    s32 m = 0; for (int i = 0; i < LA; i++) if (pk[i] > m) m = pk[i];      /* loudest sample on its way */
    float want = m > 32000 ? 32000.0f / (float)m : 1.0f;
    if (want < g) g += (want - g) * 0.12f; else g += (want - g) * 0.0001f;  /* down fast, back up slowly */
    *l = (s32)((float)ol * g); *r = (s32)((float)or_ * g);
}

/* Called once per video frame: makes the sound for that much time (48 kHz) and keeps
 * the device's queue at about 50 ms. Advances IOP time with it. */
static void spu2_frame(void);
/* kernel.c, once per VBlank: make this frame's sound (time spent is added to rt_prof[1]) */
void rt_spu2_frame(void) { double p0 = rt_prof_now(); spu2_frame(); rt_prof[1] += rt_prof_now() - p0; }
/* mix as many samples as game time has moved on, running the game's IOP sound driver alongside, and hand them to the sound card */
static void spu2_frame(void) {
    if (!rt_iopcpu_loaded()) return;
    static s16 buf[2 * 4096];
    /* Sound for the time that has really passed (game time, which also covers the intro
     * fast-forward), not a fixed 800.8 samples per frame: when the game is busy (the intro
     * video) frames come late and some are skipped, and per-frame sound left ~9 gaps a second.
     * Capped at 4096 samples (85 ms) per call. */
    extern double rt_now(void);
    static double tlast = -1, owed; double tn = rt_now();
    if (tlast < 0) tlast = tn - 1.001 / 60;
    owed += (tn - tlast) * 48000.0; tlast = tn;
    int want = (int)owed; if (want > 4096) want = 4096; if (want < 0) want = 0;
    owed -= (int)owed; 
    /* Drift correction: the sound card's clock and the PC's clock differ a little, so nudge
     * by 2 samples a frame (0.25%, not audible) to keep the queue near its target (DDRX_AUDIOMS). The old version
     * jumped to 600 or 1000 samples (+-25%), which warbled the sound. -1 = no queue to read. */
    int q = plat_audio_queued();
    extern int plat_audio_target(void); int tq = plat_audio_target();   /* samples to keep queued */
    if (q >= 0 && tq > 0) { if (q > tq + tq / 2 + 512) want -= 2; else if (q < tq / 2) want += 2; }
    if (want > 4096) want = 4096; if (want < 0) want = 0;
    for (int i = 0; i < want; i++) {
        s32 l, r; mix_one(&l, &r);
        limit(&l, &r);
        if (click_left > 0) {                            /* the phone test's click (rt.c "Phone test in a song"): 30 ms of 1 kHz, after the limiter */
            s32 c = (s32)(sin((CLICK_LEN - click_left) * (6.283185307 * 1000.0 / 48000.0)) * 16000.0); l += c; r += c; click_left--; }
        if (l > 32767) l = 32767; if (l < -32768) l = -32768;
        if (r > 32767) r = 32767; if (r < -32768) r = -32768;
        buf[2 * i] = l; buf[2 * i + 1] = r;
        /* 768 IOP clocks per sample, handed over 16 samples at a time. The count carries over
         * to the next frame: counting from 0 each frame dropped the clocks of the last few
         * samples whenever a frame's sample count wasn't a multiple of 16 (801 is not), so
         * the sound driver ran slightly behind the samples it was feeding. */
        { static int pend; if (++pend == 16) { pend = 0; double p0 = rt_prof_now(); rt_iopcpu_advance(768 * 16); rt_snd_part[0] += rt_prof_now() - p0; } }
    }
    rt_snd_part[3] += want;
    { extern int rt_turbo; double p0 = rt_prof_now(); if (rt_turbo <= 0) plat_audio_push(buf, want); rt_snd_part[2] += rt_prof_now() - p0; }   /* muted while skipping the intro */
}

/* ------------------------------------------------------------ libsd */
static u16 *vreg(Voice *v, int id) {
    switch (id) { case 0: return &v->voll; case 1: return &v->volr; case 2: return &v->pitch; case 3: return &v->adsr1; case 4: return &v->adsr2; }
    return 0;
}
/* the core register behind a libsd parameter id (mix switches and volumes) */
static u16 *creg(Core *c, int id) {
    switch (id) { case 8: return &c->mmix; case 9: return &c->mvoll; case 10: return &c->mvolr; case 13: return &c->avoll;
    case 14: return &c->avolr; case 15: return &c->bvoll; case 16: return &c->bvolr; case 11: return &c->evoll; case 12: return &c->evolr; }
    return 0;
}

/* a libsd call from the game's sound driver (fn = the libsd function number, a = its arguments): set / get voice and core parameters, key on / off, transfers to sound memory, effects, interrupt handlers */
u32 rt_spu2_libsd(int fn, u32 *a, u32 (*arg)(int)) {
    (void)arg;
    int e = a[0], ci = e & 1, vi = ((e >> 1) & 31) % 24, id = (e >> 8) & 0x7F;
    Core *c = &core[ci]; Voice *v = &c->v[vi];
    static int logn, lg = -1; if (lg < 0) lg = RT_ENV("DDRX_SDLOG") != 0; if (lg == 1 ? 0 : 0) {} if (lg && (RT_ENV("DDRX_SDLOG")[0] != '2' || ((fn == 7 && (id == 0x19 || id == 0x1B) && a[1]) || fn == 23 || fn == 11 || (fn == 5 && (id == 8 || id == 11 || id == 12)))) && logn++ < 400000) fprintf(stderr, "[libsd] %d %X %X %X %X\n", fn, a[0], a[1], a[2], a[3]);
    switch (fn) {
    case 4:                                                      /* sceSdInit */
        memset(core, 0, sizeof core); core[0].active = core[1].active = 0xFFFFFF;   /* (as at start: all voices back in ATTACK) */
        return 0;
    case 5: {                                                    /* sceSdSetParam(entry, value) */
        u16 *p = id < 8 ? vreg(v, id) : creg(c, id);
        if (p) *p = a[1];
        return 0; }
    case 6:                                                      /* sceSdGetParam(entry) */
        if (id == 5) return v->phase == OFF ? 0 : v->env;        /* ENVX */
        if (id == 6) return fixvol(v->voll) * v->env >> 15 & 0xFFFF;
        if (id == 7) return fixvol(v->volr) * v->env >> 15 & 0xFFFF;
        { u16 *p = id < 8 ? vreg(v, id) : creg(c, id); return p ? *p : 0; }
    case 7: {                                                    /* sceSdSetSwitch(entry, mask) */
        u32 m = a[1] & 0xFFFFFF;
        switch (id) {
        case 0x15: for (int i = 0; i < 24; i++) if (m & (1u << i)) key_on(c, i); break;
        case 0x16: for (int i = 0; i < 24; i++) if ((m & (1u << i)) && c->v[i].phase != OFF) { c->v[i].phase = RELEASE; c->v[i].env_wait = 0; } break;
        case 0x17: c->endx = m; break;
        case 0x18: c->vmixl = m; break;
        case 0x19: c->vmixel = m; break;
        case 0x1B: c->vmixer = m; break;
        case 0x1A: c->vmixr = m; break;
        }
        return 0; }
    case 8:                                                      /* sceSdGetSwitch(entry) */
        switch (id) { case 0x17: return c->endx; case 0x18: return c->vmixl; case 0x1A: return c->vmixr; case 0x19: return c->vmixel; case 0x1B: return c->vmixer; }
        return 0;
    case 9:                                                      /* sceSdSetAddr(entry, byte address) */
        switch (id) {
        case 0x1C: c->esa = a[1]; break; case 0x1D: c->eea = a[1]; c->esa_end = (a[1] & 0x1FFFFF) + 1; break;
        case 0x1E: c->tsa = a[1]; break; case 0x1F: c->irqa = a[1]; break;
        case 0x20: v->ssa = a[1] & 0x1FFFF0; break;
        case 0x21: v->lsa = a[1] & 0x1FFFF0; v->lsa_set = 1; break;
        case 0x22: v->nax = a[1] & 0x1FFFF0; break;
        }
        return 0;
    case 10:                                                     /* sceSdGetAddr */
        switch (id) { case 0x1C: return c->esa; case 0x1D: return c->eea; case 0x1E: return c->tsa; case 0x1F: return c->irqa;
        case 0x20: return v->ssa; case 0x21: return v->lsa; case 0x22: return v->nax; }
        return 0;
    case 11:                                                     /* sceSdSetCoreAttr(entry, value): 2 = effect (reverb) on/off */
        if ((a[0] & ~1u) == 2) core[a[0] & 1].fx_on = a[1] != 0;
        return 0;                                                /* others (IRQ, mute, S/PDIF...): not modelled */
    case 12: return (a[0] & ~1u) == 2 ? (u32)core[a[0] & 1].fx_on : 0;   /* sceSdGetCoreAttr */
    case 13: {                                                   /* sceSdNote2Pitch(center_note, center_fine, note, fine) */
        double semis = ((s16)a[2] - (s16)a[0]) + ((s16)a[3] - (s16)a[1]) / 128.0;
        double p = 4096.0 * pow(2.0, semis / 12.0);
        return p > 0x3FFF ? 0x3FFF : (u32)p; }
    case 17: {                                                   /* sceSdVoiceTrans(ch, mode, iop, spu, size) */
        Core *t = &core[a[0] & 1]; u32 iop = a[2], spu = a[3], sz = arg(4);
        if ((a[1] & 3) == 1) for (u32 k = 0; k < sz; k++) *rt_iopcpu_mem(iop + k) = sram[(spu + k) & 0x1FFFFF];
        else for (u32 k = 0; k < sz; k++) sram[(spu + k) & 0x1FFFFF] = *rt_iopcpu_mem(iop + k);
        t->vtrans_done = 1;
        return sz; }
    case 18: {                                                   /* sceSdBlockTrans(ch, mode, iop, size[, start]) */
        Core *t = &core[a[0] & 1];
        if ((a[1] & 3) == 2) { u32 pos = t->adma_addr + t->adma_pos; t->adma_on = 0; return pos; }   /* stop */
        t->adma_addr = a[2]; t->adma_size = a[3] & ~1023u; t->adma_pos = 0;
        if ((a[1] & 3) == 3) { u32 st = arg(4); if (st > a[2] && st < a[2] + a[3]) t->adma_pos = (st - a[2]) & ~1u; }
        t->adma_on = t->adma_size >= 1024;
        return 0; }
    case 19: return 1;                                           /* sceSdVoiceTransStatus: done */
    case 20: {                                                   /* sceSdBlockTransStatus: (half << 24) | address */
        Core *t = &core[a[0] & 1];
        return ((t->adma_pos / 1024) << 24) | ((t->adma_addr + t->adma_pos) & 0xFFFFFF); }
    case 23: {                                                   /* sceSdSetEffectAttr(core, attr) */
        u32 *at = (u32 *)rt_iopcpu_mem(a[1]);                    /* { int core; int mode; s16 depth_L, depth_R; int delay; int feedback; } */
        set_effect(&core[a[0] & 1], at[1] & 0xFF, at[1] & 0x100, (u16)at[2], (u16)(at[2] >> 16));
        return 0; }
    case 25: {                                                   /* sceSdClearEffectWorkArea(core, channel, mode) */
        Core *t = &core[a[0] & 1]; u32 m = a[2] & 0xFF, sz;
        if (m < 10 && rv_ok && (sz = rv_size[m]) && sz <= t->esa_end) memset(sram + t->esa_end - sz, 0, sz);
        return 0; }
    case 26: { Core *t = &core[a[0] & 1]; t->intr_fn = a[1]; t->intr_arg = a[2]; return 0; }   /* SetTransIntrHandler */
    case 28: return core[a[0] & 1].intr_arg;                     /* GetTransIntrHandlerArgument */
    case 30: { Core *t = &core[a[0] & 1]; t->adma_on = 0; return 0; }                           /* StopTrans */
    }
    static int warned; if (warned++ < 20) fprintf(stderr, "[libsd] TODO function %d\n", fn);
    return 0;
}
