/* DDR X recomp runtime - VU1 interpreter.
 * Runs the game's VU1 microprograms (uploaded by VIF1 MPG, started by MSCAL).
 * Each 64-bit instruction is an upper (FMAC) op and a lower op run together:
 * both read the registers as they were, the upper result is written last.
 * Encodings are the standard VU ones. Not modelled yet: pipeline latency (results
 * are visible at once) and MAC/status flag delay. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>

u8 rt_vu1_mem[0x4000], rt_vu1_code[0x4000];
u32 rt_vu1_vi[16];
u32 rt_vu1_top, rt_vu1_itop, rt_vu1_pc;
void rt_gif_qwords(const u32 *q, u32 nq, int path);
extern u64 rt_vblank_count;

typedef union { float f[4]; u32 u[4]; s32 s[4]; } V4;
static V4 vf[32], acc;
static float I, Q, P;
static u32 clip, mac, status, R = 0x3F800000;
#define VI rt_vu1_vi

/* log a VU1 instruction not done yet, once per different instruction word */
static void todo(const char *what, u32 w) {
    static u32 seen[128]; static int n;
    for (int i = 0; i < n; i++) if (seen[i] == w) return;
    if (n < 128) seen[n++] = w;
    fprintf(stderr, "[vu1] TODO %s %08X\n", what, w);
}
/* the PS2's float clamp (no infinities or NaNs) */
static inline float cl(float x) { return fclamp(x); }
static inline int fld(u32 w, int i) { return (w >> (24 - i)) & 1; }          /* i: 0=x 1=y 2=z 3=w */
static inline V4 *MEM(u32 a) { return (V4 *)(rt_vu1_mem + ((a & 0x3FF) * 16)); }

/* ---- SSE fast path (just a speed-up - gives the same results as the per-lane code above).
 * PCSX2 compiles VU1 programs to native code; we interpret them, so the common
 * operations do all four lanes at once with SSE (standard on every x64 CPU). */
#include <emmintrin.h>
static __m128 lanemask[16];                 /* dest field bits xyzw (x = 8) -> lane mask */
static u8 rev4[16];                         /* lane bits (x = 1) -> flag bits (x = 8) */
static int mac_used = 1;                    /* program reads MAC flags (FMEQ/FMAND/FMOR) */
u32 rt_vu1_code_dirty = 1;
/* VU1 code is loaded in pieces ("modules", one per MPG upload) at fixed spots, and each stage
 * loads its own mix. mod_id[] says which upload last wrote each instruction pair, so the
 * compiled code can be looked up per module instead of per whole-memory snapshot. */
static u16 mod_id[0x4000 / 8]; static u16 mod_next = 1;
/* dma.c: the game uploaded VU1 program code (VIF MPG) - give the changed range a new id so cached decodes and compiled routines for it are looked up again */
void rt_vu1_mpg(u32 pair, u32 npairs) {
    static int lg = -1; if (lg < 0) lg = RT_ENV("DDRX_MPGLOG") != 0;
    if (lg) { static int k; if (k++ < 400) fprintf(stderr, "[vu1] MPG upload pairs %u-%u\n", pair, pair + npairs - 1); }
    u16 id = mod_next++; if (!mod_next) mod_next = 1;
    for (u32 i = 0; i < npairs; i++) mod_id[(pair + i) & 0x7FF] = id;
}                  /* set by dma.c when an MPG upload changes the code */
static void sse_init(void) {
    static int done; if (done) return; done = 1;
    for (int m = 0; m < 16; m++) {
        u32 l[4]; for (int i = 0; i < 4; i++) l[i] = (m & (8 >> i)) ? 0xFFFFFFFFu : 0;
        memcpy(&lanemask[m], l, 16);
        rev4[m] = (u8)(((m & 1) << 3) | ((m & 2) << 1) | ((m & 4) >> 1) | ((m & 8) >> 3));
    }
}
static void scan_code(void) {               /* does any lower op read the MAC flags? */
    mac_used = 0;
    for (u32 pc = 0; pc < 0x4000; pc += 8) {
        u32 lo, up; memcpy(&lo, rt_vu1_code + pc, 4); memcpy(&up, rt_vu1_code + pc + 4, 4);
        if (up & 0x80000000u) continue;     /* lower word is an immediate */
        u32 op = lo >> 25; if (!(lo >> 31) && (op == 0x18 || op == 0x1A || op == 0x1B)) { mac_used = 1; return; }
    }
}
static const float FMAX_ = 3.4028235e38f;
static inline __m128 sclamp(__m128 r) {     /* same as fclamp() on each lane: NaN -> 0, then +-max */
    r = _mm_and_ps(r, _mm_cmpord_ps(r, r));
    r = _mm_min_ps(r, _mm_set1_ps(FMAX_));
    return _mm_max_ps(r, _mm_set1_ps(-FMAX_));
}
/* SSE helpers for the fast path: load a register / copy one of its 4 parts to all 4 (the "broadcast" instruction forms) / work out the MAC zero and sign flags for the written parts */
static inline __m128 LD(const V4 *v) { return _mm_loadu_ps(v->f); }
static inline void wmask(V4 *d, __m128 v, u32 dest4) {   /* write only the chosen fields */
    if (dest4 == 15) { _mm_storeu_ps(d->f, v); return; }
    __m128 m = lanemask[dest4];
    _mm_storeu_ps(d->f, _mm_or_ps(_mm_and_ps(m, v), _mm_andnot_ps(m, LD(d))));
}
/* copy one lane (x/y/z/w) of t into all four - the ".x/.y/.z/.w" broadcast ops */
static inline __m128 bcast(__m128 t, int bc) {
    switch (bc) { case 0: return _mm_shuffle_ps(t, t, 0x00); case 1: return _mm_shuffle_ps(t, t, 0x55);
                  case 2: return _mm_shuffle_ps(t, t, 0xAA); default: return _mm_shuffle_ps(t, t, 0xFF); }
}
/* the MAC flags (zero / sign per lane) an op would set for result v */
static inline u32 mac_of(__m128 v, u32 dest4) {
    u32 z = rev4[_mm_movemask_ps(_mm_cmpeq_ps(v, _mm_setzero_ps()))] & dest4;
    u32 sg = rev4[_mm_movemask_ps(v)] & dest4;
    return z | (sg << 4);
}

/* write an FMAC result and update the MAC flags for the written fields */
static void setmac(u32 w, const float *r) {
    u32 m = 0;
    for (int i = 0; i < 4; i++) if (fld(w, i)) {
        if (r[i] == 0.0f) m |= 1u << (3 - i);
        if (signbit(r[i])) m |= 1u << (7 - i);
    }
    mac = m;
}

/* ------------------------------------------------------------ upper */
typedef struct { int dst; float r[4]; u32 w; int toacc; int raw; u32 ru[4]; int fast; __m128 v; int nomac; } UpRes;   /* nomac: ITOF / ABS leave the MAC flags alone */

/* which upper ops have an SSE fast path. k: 0 add 1 sub 2 madd 3 msub 4 max 5 min 6 mul,
 * -1 none; tsel: 0 broadcast field, 1 Q, 2 I, 3 full vector; acc_out: result goes to ACC */
static void up_class(u32 w, int *kk, int *ts, int *ao) {
    int fn = w & 63, k = -1, tsel = 0, acc_out = 0;
    if (fn < 0x30) {
        static const signed char K[0x30] = { 0,0,0,0, 1,1,1,1, 2,2,2,2, 3,3,3,3, 4,4,4,4, 5,5,5,5, 6,6,6,6,
            6,4,6,5, 0,2,0,2, 1,3,1,3, 0,2,6,4, 1,3,-1,5 };
        static const signed char TS[0x30] = { 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
            1,2,2,2, 1,1,2,2, 1,1,2,2, 3,3,3,3, 3,3,3,3 };
        k = K[fn]; tsel = TS[fn];
    } else if (fn >= 0x3C) {
        int op2 = ((w >> 4) & 0x7C) | (w & 3);
        static const signed char K2[0x30] = { 0,0,0,0, 1,1,1,1, 2,2,2,2, 3,3,3,3, -1,-1,-1,-1, -1,-1,-1,-1, 6,6,6,6,
            6,-1,6,-1, 0,2,0,2, 1,3,1,3, 0,2,6,-1, 1,3,-1,-1 };
        static const signed char TS2[0x30] = { 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
            1,0,2,0, 1,1,2,2, 1,1,2,2, 3,3,3,0, 3,3,0,0 };
        if (op2 < 0x30) { k = K2[op2]; tsel = TS2[op2]; acc_out = 1; }
    }
    *kk = k; *ts = tsel; *ao = acc_out;
}
/* fast path for the common upper instructions (add, subtract, multiply and the multiply-add family): all 4 parts at once with SSE */
static inline void up_fast(UpRes *o, u32 w, int k, int tsel, int acc_out) {
    int ft = (w >> 16) & 31, fs = (w >> 11) & 31, fd = (w >> 6) & 31, bc = w & 3;
    __m128 Sv = LD(&vf[fs]), Tv;
    switch (tsel) { case 0: Tv = bcast(LD(&vf[ft]), bc); break; case 1: Tv = _mm_set1_ps(Q); break;
                    case 2: Tv = _mm_set1_ps(I); break; default: Tv = LD(&vf[ft]); }
    __m128 rv;
    switch (k) {
    case 0: rv = _mm_add_ps(Sv, Tv); break;
    case 1: rv = _mm_sub_ps(Sv, Tv); break;
    case 2: rv = _mm_add_ps(LD(&acc), _mm_mul_ps(Sv, Tv)); break;
    case 3: rv = _mm_sub_ps(LD(&acc), _mm_mul_ps(Sv, Tv)); break;
    case 4: rv = _mm_max_ps(Sv, Tv); break;
    case 5: rv = _mm_min_ps(Sv, Tv); break;
    default: rv = _mm_mul_ps(Sv, Tv); break;
    }
    o->w = w; o->raw = 0; o->v = sclamp(rv); o->fast = 1; o->nomac = 0;
    if (acc_out) { o->toacc = 1; o->dst = 0; } else { o->toacc = 0; o->dst = fd; }
}

/* Decode cache (a speed-up): each instruction pair is classified once per program
 * upload instead of every time it runs. 3D stage programs are ~60% NOPs (pipeline padding),
 * which now cost almost nothing. */
typedef struct { u8 ok, uk, k, tsel, acc, lnop; } Dec;   /* uk: 0 NOP, 1 fast, 2 general */
static Dec dec[0x4000 / 8];
/* decode one instruction pair once (which fast-path form the upper half is, if any), kept per program address until the code changes */
static void dec_fill(Dec *d, u32 up, u32 lo) {
    int k, ts, ao; d->ok = 1;
    int fn = up & 63, op2 = ((up >> 4) & 0x7C) | (up & 3);
    if (fn >= 0x3C && (op2 == 0x2B || op2 == 0x2F)) d->uk = 0;          /* upper NOP */
    else { up_class(up, &k, &ts, &ao); if (k >= 0) { d->uk = 1; d->k = k; d->tsel = ts; d->acc = ao; } else d->uk = 2; }
    /* lower NOP is MOVE to VF00 (0x8000033C); with the I bit the lower word is data */
    d->lnop = (up >> 31) || ((lo >> 31) && (lo & 63) >= 0x3C && (((lo >> 4) & 0x7C) | (lo & 3)) == 0x30 && !((lo >> 16) & 31));
}

/* run one upper instruction (the float half of a pair); the result is held in "o" and written by upper_commit after the lower half has read its inputs, as on the real VU */
static void upper(u32 w, UpRes *o) {
    int ft = (w >> 16) & 31, fs = (w >> 11) & 31, fd = (w >> 6) & 31, fn = w & 63, bc = w & 3;
    float *S = vf[fs].f, *T = vf[ft].f, *A = acc.f;
    o->dst = -1; o->w = w; o->toacc = 0; o->raw = 0; o->fast = 0; o->nomac = 0;
    float *r = o->r;
    {   /* SSE fast path for the common FMAC ops; anything else falls through to the per-lane code */
        int k, tsel, acc_out; up_class(w, &k, &tsel, &acc_out);
        if (k >= 0) { up_fast(o, w, k, tsel, acc_out); return; }
    }
    {
        int k = -1, tsel = 0, acc_out = 0;
        if (0) {
            static const signed char K[0x30] = { 0,0,0,0, 1,1,1,1, 2,2,2,2, 3,3,3,3, 4,4,4,4, 5,5,5,5, 6,6,6,6,
                6,4,6,5, 0,2,0,2, 1,3,1,3, 0,2,6,4, 1,3,-1,5 };
            static const signed char TS[0x30] = { 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
                1,2,2,2, 1,1,2,2, 1,1,2,2, 3,3,3,3, 3,3,3,3 };
            k = K[fn]; tsel = TS[fn];
        } else if (0) {
            int op2 = ((w >> 4) & 0x7C) | (w & 3);
            static const signed char K2[0x30] = { 0,0,0,0, 1,1,1,1, 2,2,2,2, 3,3,3,3, -1,-1,-1,-1, -1,-1,-1,-1, 6,6,6,6,
                6,-1,6,-1, 0,2,0,2, 1,3,1,3, 0,2,6,-1, 1,3,-1,-1 };
            static const signed char TS2[0x30] = { 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
                1,0,2,0, 1,1,2,2, 1,1,2,2, 3,3,3,0, 3,3,0,0 };
            if (op2 < 0x30) { k = K2[op2]; tsel = TS2[op2]; acc_out = 1; }
        }
        if (k >= 0) {
            __m128 Sv = LD(&vf[fs]), Tv;
            switch (tsel) { case 0: Tv = bcast(LD(&vf[ft]), bc); break; case 1: Tv = _mm_set1_ps(Q); break;
                            case 2: Tv = _mm_set1_ps(I); break; default: Tv = LD(&vf[ft]); }
            __m128 rv;
            switch (k) {
            case 0: rv = _mm_add_ps(Sv, Tv); break;
            case 1: rv = _mm_sub_ps(Sv, Tv); break;
            case 2: rv = _mm_add_ps(LD(&acc), _mm_mul_ps(Sv, Tv)); break;
            case 3: rv = _mm_sub_ps(LD(&acc), _mm_mul_ps(Sv, Tv)); break;
            case 4: rv = _mm_max_ps(Sv, Tv); break;
            case 5: rv = _mm_min_ps(Sv, Tv); break;
            default: rv = _mm_mul_ps(Sv, Tv); break;
            }
            o->v = sclamp(rv); o->fast = 1;
            if (acc_out) { o->toacc = 1; o->dst = 0; } else o->dst = fd;
            return;
        }
    }
    #define OUT(expr) do { for (int i = 0; i < 4; i++) if (fld(w, i)) r[i] = cl(expr); o->dst = fd; } while (0)
    #define OACC(expr) do { for (int i = 0; i < 4; i++) if (fld(w, i)) r[i] = cl(expr); o->toacc = 1; o->dst = 0; } while (0)
    if (fn < 0x3C) {
        switch (fn) {
        case 0x00: case 0x01: case 0x02: case 0x03: OUT(S[i] + T[bc]); return;
        case 0x04: case 0x05: case 0x06: case 0x07: OUT(S[i] - T[bc]); return;
        case 0x08: case 0x09: case 0x0A: case 0x0B: OUT(A[i] + S[i] * T[bc]); return;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: OUT(A[i] - S[i] * T[bc]); return;
        case 0x10: case 0x11: case 0x12: case 0x13: OUT(fmaxf(S[i], T[bc])); return;
        case 0x14: case 0x15: case 0x16: case 0x17: OUT(fminf(S[i], T[bc])); return;
        case 0x18: case 0x19: case 0x1A: case 0x1B: OUT(S[i] * T[bc]); return;
        case 0x1C: OUT(S[i] * Q); return;
        case 0x1D: OUT(fmaxf(S[i], I)); return;
        case 0x1E: OUT(S[i] * I); return;
        case 0x1F: OUT(fminf(S[i], I)); return;
        case 0x20: OUT(S[i] + Q); return;
        case 0x21: OUT(A[i] + S[i] * Q); return;
        case 0x22: OUT(S[i] + I); return;
        case 0x23: OUT(A[i] + S[i] * I); return;
        case 0x24: OUT(S[i] - Q); return;
        case 0x25: OUT(A[i] - S[i] * Q); return;
        case 0x26: OUT(S[i] - I); return;
        case 0x27: OUT(A[i] - S[i] * I); return;
        case 0x28: OUT(S[i] + T[i]); return;
        case 0x29: OUT(A[i] + S[i] * T[i]); return;
        case 0x2A: OUT(S[i] * T[i]); return;
        case 0x2B: OUT(fmaxf(S[i], T[i])); return;
        case 0x2C: OUT(S[i] - T[i]); return;
        case 0x2D: OUT(A[i] - S[i] * T[i]); return;
        case 0x2E: {                                                     /* OPMSUB */
            float t[3] = { A[0] - S[1]*T[2], A[1] - S[2]*T[0], A[2] - S[0]*T[1] };
            for (int i = 0; i < 3; i++) r[i] = cl(t[i]); o->w = (w & ~0x1E00000u) | 0x1C00000u; o->dst = fd; return; }
        case 0x2F: OUT(fminf(S[i], T[i])); return;
        }
        todo("upper", w); return;
    }
    int op2 = ((w >> 4) & 0x7C) | (w & 3);
    switch (op2) {
    case 0x00: case 0x01: case 0x02: case 0x03: OACC(S[i] + T[bc]); return;
    case 0x04: case 0x05: case 0x06: case 0x07: OACC(S[i] - T[bc]); return;
    case 0x08: case 0x09: case 0x0A: case 0x0B: OACC(A[i] + S[i] * T[bc]); return;
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: OACC(A[i] - S[i] * T[bc]); return;
    case 0x10: case 0x11: case 0x12: case 0x13: {                        /* ITOF0/4/12/15 */
        static const float sc[4] = { 1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768 };
        for (int i = 0; i < 4; i++) if (fld(w, i)) r[i] = (float)vf[fs].s[i] * sc[op2 & 3];
        o->dst = ft; o->raw = 0; o->nomac = 1; return; }
    case 0x14: case 0x15: case 0x16: case 0x17: {                        /* FTOI0/4/12/15 */
        static const float sc[4] = { 1.0f, 16.0f, 4096.0f, 32768.0f };
        for (int i = 0; i < 4; i++) if (fld(w, i)) o->ru[i] = (u32)rt_cvtw(S[i] * sc[op2 & 3]);
        o->dst = ft; o->raw = 1; return; }
    case 0x18: case 0x19: case 0x1A: case 0x1B: OACC(S[i] * T[bc]); return;
    case 0x1C: OACC(S[i] * Q); return;
    case 0x1D: for (int i = 0; i < 4; i++) if (fld(w, i)) r[i] = fabsf(S[i]); o->dst = ft; o->nomac = 1; return;
    case 0x1E: OACC(S[i] * I); return;
    case 0x1F: {                                                         /* CLIPw */
        float l = fabsf(T[3]); u32 f = 0;
        if (S[0] > l) f |= 1; if (S[0] < -l) f |= 2; if (S[1] > l) f |= 4;
        if (S[1] < -l) f |= 8; if (S[2] > l) f |= 16; if (S[2] < -l) f |= 32;
        clip = ((clip << 6) | f) & 0xFFFFFF; return; }
    case 0x20: OACC(S[i] + Q); return;
    case 0x21: OACC(A[i] + S[i] * Q); return;
    case 0x22: OACC(S[i] + I); return;
    case 0x23: OACC(A[i] + S[i] * I); return;
    case 0x24: OACC(S[i] - Q); return;
    case 0x25: OACC(A[i] - S[i] * Q); return;
    case 0x26: OACC(S[i] - I); return;
    case 0x27: OACC(A[i] - S[i] * I); return;
    case 0x28: OACC(S[i] + T[i]); return;
    case 0x29: OACC(A[i] + S[i] * T[i]); return;
    case 0x2A: OACC(S[i] * T[i]); return;
    case 0x2B: case 0x2F: return;                                        /* NOP */
    case 0x2C: OACC(S[i] - T[i]); return;
    case 0x2D: OACC(A[i] - S[i] * T[i]); return;
    case 0x2E: r[0] = cl(S[1]*T[2]); r[1] = cl(S[2]*T[0]); r[2] = cl(S[0]*T[1]);   /* OPMULA */
               o->toacc = 1; o->dst = 0; o->w = (w & ~0x1E00000u) | 0x1C00000u; return;
    }
    todo("upper special", w);
}
/* write an upper instruction's result to its register or the accumulator (only the selected parts) and set the flags */
static void upper_commit(UpRes *o) {
    if (o->dst < 0) return;
    if (o->fast) {
        u32 d4 = (o->w >> 21) & 15;
        /* A result sent to VF00 is thrown away but still sets the MAC flags: the game's skinning
         * code does "MULw VF00, VFn, VF01" and tests the flags (FMAND) to pick a path per vertex.
         * We used to skip the flags for VF00 (and for any instruction with the I bit, bit 31 of
         * the upper word, which was misused as the "no flags" mark): wrong branches, so parts of
         * dancers' models were placed wrong. */
        if (o->toacc) wmask(&acc, o->v, d4); else if (o->dst) wmask(&vf[o->dst], o->v, d4);
        if (mac_used && !o->nomac) mac = mac_of(o->v, d4);
        return;
    }
    if (o->raw) { if (o->dst) for (int i = 0; i < 4; i++) if (fld(o->w, i)) vf[o->dst].u[i] = o->ru[i]; return; }
    V4 *d = o->toacc ? &acc : &vf[o->dst];
    if (o->toacc || o->dst) for (int i = 0; i < 4; i++) if (fld(o->w, i)) d->f[i] = o->r[i];
    if (mac_used && !o->nomac) setmac(o->w, o->r);                  /* VF00 as destination: flags only */
}

/* ------------------------------------------------------------ GIF kick (PATH1) */
static int vu1_gif_mute; static u64 vu1_gif_hash; static double vu1_gif_time;
u32 rt_vu1_jobs[2];                                       /* log: jobs run interpreted / compiled */
static void (*vu1_compiled)(u32);                         /* (declared again below, with the compiled-program code) */           /* DDRX_VUCHECK: compare output without drawing twice */
static void xgkick(u32 addr) {
    /* walk GIF tags in VU memory until EOP, then hand the qwords to the GIF */
    static u32 buf[0x4000 / 4];
    u32 a = addr & 0x3FF, n = 0;
    for (int guard = 0; guard < 1024; guard++) {
        u32 *t = (u32 *)(rt_vu1_mem + a * 16);
        memcpy(buf + n * 4, t, 16); n++; a = (a + 1) & 0x3FF;
        u32 nloop = t[0] & 0x7FFF, eop = (t[0] >> 15) & 1, flg = (t[1] >> 26) & 3, nreg = (t[1] >> 28) & 15;
        if (!nreg) nreg = 16;
        u32 nq = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        for (u32 k = 0; k < nq && n < 1024; k++) { memcpy(buf + n * 4, rt_vu1_mem + a * 16, 16); n++; a = (a + 1) & 0x3FF; }
        if (eop) break;
    }
    static int lg = -1; if (lg < 0) lg = RT_ENV("DDRX_VULOG") != 0;
    if (lg) { static int k; if (k++ < 6) { fprintf(stderr, "[vu1] xgkick @%03X %u qw:", addr & 0x3FF, n);
        for (u32 i = 0; i < n && i < 8; i++) fprintf(stderr, " [%08X %08X %08X %08X]", buf[i*4], buf[i*4+1], buf[i*4+2], buf[i*4+3]); fputc('\n', stderr); } }
    double g0 = rt_prof_now();
    if (vu1_gif_mute) { for (u32 i = 0; i < n * 4; i++) vu1_gif_hash = (vu1_gif_hash ^ buf[i]) * 0x100000001B3ull; return; }
    rt_gif_qwords(buf, n, 1);
    vu1_gif_time += rt_prof_now() - g0;                  /* drawing, not VU1 math (log) */
}

/* ------------------------------------------------------------ lower */
static inline s32 imm11(u32 w) { return ((s32)(w << 21)) >> 21; }
/* the "elementary function" instructions that leave their result in P: sums of squares, square roots and reciprocals, arctangent, sine, exp */
static void efu(int op, int fs, int fsf) {
    float *S = vf[fs].f;
    switch (op) {
    case 0x70: P = S[0]*S[0] + S[1]*S[1] + S[2]*S[2]; break;                     /* ESADD */
    case 0x71: { float d = S[0]*S[0] + S[1]*S[1] + S[2]*S[2]; P = d ? 1 / d : 3.4e38f; break; } /* ERSADD */
    case 0x72: P = sqrtf(S[0]*S[0] + S[1]*S[1] + S[2]*S[2]); break;              /* ELENG */
    case 0x73: { float d = sqrtf(S[0]*S[0] + S[1]*S[1] + S[2]*S[2]); P = d ? 1 / d : 3.4e38f; break; } /* ERLENG */
    case 0x74: P = atanf(S[1] / S[0]); break;                                     /* EATANxy */
    case 0x75: P = atanf(S[2] / S[0]); break;                                     /* EATANxz */
    case 0x76: P = S[0] + S[1] + S[2] + S[3]; break;                              /* ESUM */
    case 0x78: P = sqrtf(fabsf(S[fsf])); break;                                   /* ESQRT */
    case 0x79: { float d = sqrtf(fabsf(S[fsf])); P = d ? 1 / d : 3.4e38f; break; } /* ERSQRT */
    case 0x7A: P = S[fsf] ? 1 / S[fsf] : 3.4e38f; break;                          /* ERCPR */
    case 0x7C: P = sinf(S[fsf]); break;                                           /* ESIN */
    case 0x7D: P = atanf(S[fsf]); break;                                          /* EATAN */
    case 0x7E: P = expf(-S[fsf]); break;                                          /* EEXP */
    }
}

/* returns: 0 continue, 1 branch taken (target in *tgt) */
static int lower(u32 w, u32 pc, u32 *tgt) {
    int it = (w >> 16) & 31, is = (w >> 11) & 31, id = (w >> 6) & 31;
    int ft = it, fs = is;
    u32 dest = w;     /* field bits 21-24 */
    if (w >> 31) {
        u32 fn = w & 63;
        if (fn < 0x3C) {
            switch (fn) {
            case 0x30: if (id) VI[id & 15] = (u16)(VI[is & 15] + VI[it & 15]); return 0;    /* IADD */
            case 0x31: if (id) VI[id & 15] = (u16)(VI[is & 15] - VI[it & 15]); return 0;    /* ISUB */
            case 0x32: if (it) VI[it & 15] = (u16)(VI[is & 15] + (((s32)(w << 21)) >> 27)); return 0; /* IADDI */
            case 0x34: if (id) VI[id & 15] = VI[is & 15] & VI[it & 15]; return 0;           /* IAND */
            case 0x35: if (id) VI[id & 15] = VI[is & 15] | VI[it & 15]; return 0;           /* IOR */
            }
            todo("lower", w); return 0;
        }
        int op2 = ((w >> 4) & 0x7C) | (w & 3);
        int fsf = (w >> 21) & 3, ftf = (w >> 23) & 3;
        switch (op2) {
        case 0x30: if (ft) wmask(&vf[ft], LD(&vf[fs]), (dest >> 21) & 15); return 0;   /* MOVE (SSE) */
        case 0x31: { V4 s = vf[fs]; if (ft) for (int i = 0; i < 4; i++) if (fld(dest, i)) vf[ft].u[i] = s.u[(i + 1) & 3]; return 0; } /* MR32 */
        case 0x34: { V4 *m = MEM(VI[is & 15]); if (ft) wmask(&vf[ft], LD(m), (dest >> 21) & 15); if (is & 15) VI[is & 15]++; return 0; } /* LQI (SSE) */
        case 0x35: { V4 *m = MEM(VI[it & 15]); wmask(m, LD(&vf[fs]), (dest >> 21) & 15); if (it & 15) VI[it & 15]++; return 0; } /* SQI (SSE) */
        case 0x36: { if (is & 15) VI[is & 15]--; V4 *m = MEM(VI[is & 15]); if (ft) for (int i = 0; i < 4; i++) if (fld(dest, i)) vf[ft].u[i] = m->u[i]; return 0; } /* LQD */
        case 0x37: { if (it & 15) VI[it & 15]--; V4 *m = MEM(VI[it & 15]); for (int i = 0; i < 4; i++) if (fld(dest, i)) m->u[i] = vf[fs].u[i]; return 0; } /* SQD */
        case 0x38: { float d = vf[ft].f[ftf]; Q = d == 0 ? 3.4028235e38f : cl(vf[fs].f[fsf] / d); return 0; }  /* DIV */
        case 0x39: Q = sqrtf(fabsf(vf[ft].f[ftf])); return 0;                                                   /* SQRT */
        case 0x3A: { float d = sqrtf(fabsf(vf[ft].f[ftf])); Q = d == 0 ? 3.4028235e38f : cl(vf[fs].f[fsf] / d); return 0; } /* RSQRT */
        case 0x3B: return 0;                                                                                     /* WAITQ */
        case 0x3C: if (it & 15) VI[it & 15] = vf[fs].u[fsf] & 0xFFFF; return 0;                                  /* MTIR */
        case 0x3D: if (ft) for (int i = 0; i < 4; i++) if (fld(dest, i)) vf[ft].s[i] = (s16)VI[is & 15]; return 0; /* MFIR */
        case 0x3E: { V4 *m = MEM(VI[is & 15]); for (int i = 0; i < 4; i++) if (fld(dest, i)) { if (it & 15) VI[it & 15] = m->u[i] & 0xFFFF; } return 0; } /* ILWR */
        case 0x3F: { V4 *m = MEM(VI[is & 15]); for (int i = 0; i < 4; i++) if (fld(dest, i)) m->u[i] = VI[it & 15]; return 0; } /* ISWR */
        case 0x40: R = (R ^ (R << 13) ^ (R >> 17) ^ (R << 5)); R = (R & 0x7FFFFF) | 0x3F800000;                  /* RNEXT */
                   if (ft) for (int i = 0; i < 4; i++) if (fld(dest, i)) vf[ft].u[i] = R; return 0;
        case 0x41: if (ft) for (int i = 0; i < 4; i++) if (fld(dest, i)) vf[ft].u[i] = R; return 0;           /* RGET */
        case 0x42: R = 0x3F800000 | (vf[fs].u[fsf] & 0x7FFFFF); return 0;                                       /* RINIT */
        case 0x43: R = 0x3F800000 | ((R ^ vf[fs].u[fsf]) & 0x7FFFFF); return 0;                                 /* RXOR */
        case 0x64: if (ft) for (int i = 0; i < 4; i++) if (fld(dest, i)) vf[ft].f[i] = P; return 0;             /* MFP */
        case 0x68: if (it & 15) VI[it & 15] = rt_vu1_top; return 0;                                             /* XTOP */
        case 0x69: if (it & 15) VI[it & 15] = rt_vu1_itop; return 0;                                            /* XITOP */
        case 0x6C: xgkick(VI[is & 15]); return 0;                                                               /* XGKICK */
        case 0x7B: return 0;                                                                                     /* WAITP */
        default: if (op2 >= 0x70 && op2 <= 0x7E) { efu(op2, fs, fsf); return 0; }
        }
        todo("lower special", w); return 0;
    }
    u32 op = w >> 25;
    s32 im = imm11(w);
    switch (op) {
    case 0x00: { V4 *m = MEM(VI[is & 15] + im); if (ft) wmask(&vf[ft], LD(m), (dest >> 21) & 15); return 0; } /* LQ (SSE) */
    case 0x01: { V4 *m = MEM(VI[it & 15] + im); wmask(m, LD(&vf[fs]), (dest >> 21) & 15); return 0; }          /* SQ (SSE) */
    case 0x04: { V4 *m = MEM(VI[is & 15] + im); for (int i = 0; i < 4; i++) if (fld(dest, i)) { if (it & 15) VI[it & 15] = m->u[i] & 0xFFFF; } return 0; } /* ILW */
    case 0x05: { V4 *m = MEM(VI[is & 15] + im); for (int i = 0; i < 4; i++) if (fld(dest, i)) m->u[i] = VI[it & 15]; return 0; }          /* ISW */
    case 0x08: if (it & 15) VI[it & 15] = (u16)(VI[is & 15] + (((w >> 10) & 0x7800) | (w & 0x7FF))); return 0;  /* IADDIU */
    case 0x09: if (it & 15) VI[it & 15] = (u16)(VI[is & 15] - (((w >> 10) & 0x7800) | (w & 0x7FF))); return 0;  /* ISUBIU */
    case 0x10: VI[1] = (clip & 0xFFFFFF) == (w & 0xFFFFFF); return 0;                    /* FCEQ */
    case 0x11: clip = w & 0xFFFFFF; return 0;                                             /* FCSET */
    case 0x12: VI[1] = (clip & w & 0xFFFFFF) != 0; return 0;                              /* FCAND */
    case 0x13: VI[1] = ((clip | w) & 0xFFFFFF) == 0xFFFFFF; return 0;                      /* FCOR */
    case 0x14: if (it & 15) VI[it & 15] = (status & 0xFFF) == ((((w >> 10) & 0x800) | (w & 0x7FF))); return 0; /* FSEQ */
    case 0x15: status = (status & 0x3F) | ((((w >> 10) & 0x800) | (w & 0x7FF)) & 0xFC0); return 0;            /* FSSET */
    case 0x16: if (it & 15) VI[it & 15] = status & ((((w >> 10) & 0x800) | (w & 0x7FF))); return 0;          /* FSAND */
    case 0x17: if (it & 15) VI[it & 15] = status | ((((w >> 10) & 0x800) | (w & 0x7FF))); return 0;          /* FSOR */
    case 0x18: if (it & 15) VI[it & 15] = (mac & 0xFFFF) == VI[is & 15]; return 0;        /* FMEQ */
    case 0x1A: if (it & 15) VI[it & 15] = mac & VI[is & 15]; return 0;                   /* FMAND */
    case 0x1B: if (it & 15) VI[it & 15] = mac | VI[is & 15]; return 0;                   /* FMOR */
    case 0x1C: if (it & 15) VI[it & 15] = clip & 0xFFF; return 0;                        /* FCGET */
    case 0x20: *tgt = pc + 8 + im * 8; return 1;                                          /* B */
    case 0x21: if (it & 15) VI[it & 15] = (pc + 16) / 8; *tgt = pc + 8 + im * 8; return 1; /* BAL */
    case 0x24: *tgt = VI[is & 15] * 8; return 1;                                          /* JR */
    case 0x25: { u32 t = VI[is & 15] * 8; if (it & 15) VI[it & 15] = (pc + 16) / 8; *tgt = t; return 1; } /* JALR */
    case 0x28: *tgt = pc + 8 + im * 8; return VI[it & 15] == VI[is & 15];                 /* IBEQ */
    case 0x29: *tgt = pc + 8 + im * 8; return VI[it & 15] != VI[is & 15];                 /* IBNE */
    case 0x2C: *tgt = pc + 8 + im * 8; return (s16)VI[is & 15] < 0;                       /* IBLTZ */
    case 0x2D: *tgt = pc + 8 + im * 8; return (s16)VI[is & 15] > 0;                       /* IBGTZ */
    case 0x2E: *tgt = pc + 8 + im * 8; return (s16)VI[is & 15] <= 0;                      /* IBLEZ */
    case 0x2F: *tgt = pc + 8 + im * 8; return (s16)VI[is & 15] >= 0;                      /* IBGEZ */
    }
    todo("lower op", w); return 0;
}

/* ------------------------------------------------------------ run */
static void vu1_run_(u32 pc);
/* DDRX_VUREC=file:first:count saves real VU1 jobs (state before and after) for the
 * replay benchmark in test/vubench.c. Test option only; off by default. */
static FILE *vurec; static long vurec_first, vurec_left, vurec_n;
static int e_count(void) {   /* with count 0, just report how many jobs have run, every 1000 */
    static int on = -1; if (on < 0) { const char *e = RT_ENV("DDRX_VUREC"); on = e && strstr(e, ":0") && e[strlen(e)-1] == '0' && e[strlen(e)-2] == ':'; }
    static long n; if (on && ++n % 20000 == 0) fprintf(stderr, "[vu1] job %ld at vblank %llu\n", n, (unsigned long long)rt_vblank_count);
    return 0;
}
/* test tool (DDRX_VUREC=file:first:count): save the whole VU1 state before and after a run, to compare the compiled routines against the interpreter offline */
static void vurec_state(void) {
    fwrite(rt_vu1_mem, 1, 0x4000, vurec); fwrite(vf, sizeof vf, 1, vurec); fwrite(&acc, sizeof acc, 1, vurec);
    fwrite(VI, 4, 16, vurec); fwrite(&I, 4, 1, vurec); fwrite(&Q, 4, 1, vurec); fwrite(&P, 4, 1, vurec);
    u32 x[5] = { clip, mac, status, R, rt_vu1_pc }; fwrite(x, 4, 5, vurec);
}
/* dma.c: run the VU1 program from "pc" until its end bit (VIF MSCAL / MSCNT): a routine compiled by vu1recomp.py if this exact code has one, else the interpreter */
void rt_vu1_run(u32 pc) {
    static int init; if (!init) { init = 1; const char *e = RT_ENV("DDRX_VUREC");
        if (e) { char fn[256]; long a = 0, b = 0; if (sscanf(e, "%255[^:]:%ld:%ld", fn, &a, &b) == 3) { vurec = b ? fopen(fn, "wb") : 0; vurec_first = a; vurec_left = b; } } }
    if (e_count()) {}
    int rec = 0;
    if (vurec && vurec_left > 0 && (long)rt_vblank_count >= vurec_first) {   /* first = video frame number */ rec = 1; vurec_left--;
        u32 h[3] = { pc, rt_vu1_top, rt_vu1_itop }; fwrite(h, 4, 3, vurec); fwrite(rt_vu1_code, 1, 0x4000, vurec); vurec_state(); }
    double p0 = rt_prof_now(), gt = vu1_gif_time; vu1_run_(pc);
    rt_prof[6] += (rt_prof_now() - p0) - (vu1_gif_time - gt);   /* VU1 math only (drawing it sends is counted as drawing) */
    rt_vu1_jobs[vu1_compiled != 0]++;
    if (rec) { vurec_state(); if (!vurec_left) { fclose(vurec); vurec = 0; fprintf(stderr, "[vu1] recording done\n"); } }
}
/* ---- compiled VU1 code (vu1recomp.py -> gen/vu1gen.h, made by build.bat) ----
 * Compiled per entry point: when a job starts at a pc, the instructions it can reach are
 * traced and fingerprinted. Stages that load different mixes of the game's 3D code still
 * share the compiled routine as long as the reachable code is the same. A routine that
 * leaves its traced code (an indirect jump elsewhere) hands over to the interpreter
 * mid-job with the exact state (pending branch, end bit), so results are identical. */
static int vu1_h_exit, vu1_h_eb, vu1_h_bp; static u32 vu1_h_pc, vu1_h_bt;   /* hand-over to the interpreter */
#define VU1_EXIT(p_, eb_, bp_, bt_) do { vu1_h_pc = (p_); vu1_h_eb = (eb_); vu1_h_bp = (bp_); vu1_h_bt = (bt_); vu1_h_exit = 1; return; } while (0)
#include "vu1gen.h"                                       /* always made by build.bat (may hold no routines) */
typedef void (*vu1fn)(u32);
static vu1fn entry_fn[0x4000 / 8]; static u8 entry_done[0x4000 / 8];
#ifdef _WIN32
#include <direct.h>
#define vu1_mkdir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define vu1_mkdir(p) mkdir(p, 0755)
#endif
static int vu1_is_branch(u32 lo, u32 up, u32 *tgt, int *uncond, int pair) {   /* static control flow of one pair */
    if (up >> 31) return 0;
    if (lo >> 31) return 0;
    u32 op = lo >> 25; int im = (int)(lo & 0x7FF); if (im & 0x400) im -= 0x800;
    *tgt = (u32)(pair + 1 + im) & 0x7FF; *uncond = 0;
    switch (op) {
    case 0x20: case 0x21: *uncond = 1; return 1;                       /* B, BAL */
    case 0x24: case 0x25: *uncond = 1; return 2;                       /* JR, JALR: target unknown */
    case 0x28: case 0x29: case 0x2C: case 0x2D: case 0x2E: case 0x2F: return 1;
    }
    return 0;
}
/* trace the pairs a job starting at pair e can reach; returns the count, fills list[] in order */
static int vu1_reach(u32 e, u16 *list) {
    static u8 seen[0x800], nofall[0x800]; memset(seen, 0, sizeof seen); memset(nofall, 0, sizeof nofall);
    u16 stack[0x800]; int sp = 0, n = 0; stack[sp++] = (u16)e; seen[e] = 1;
    while (sp) {
        u32 p = stack[--sp], lo, up; memcpy(&lo, rt_vu1_code + p * 8, 4); memcpy(&up, rt_vu1_code + p * 8 + 4, 4);
        u32 nx[3]; int nn = 0, unc = 0; u32 t;
        int br = vu1_is_branch(lo, up, &t, &unc, (int)p);
        if (!nofall[p]) nx[nn++] = (p + 1) & 0x7FF;
        if (br == 1) nx[nn++] = t;
        if (br && unc) nofall[(p + 1) & 0x7FF] = 1;                     /* delay slot of B/JR: no fall-through after it */
        if (up & 0x40000000u) nofall[(p + 1) & 0x7FF] = 1;              /* E bit: the next pair is the last */
        for (int k = 0; k < nn; k++) if (!seen[nx[k]]) { seen[nx[k]] = 1; stack[sp++] = (u16)nx[k]; }
    }
    for (u32 p = 0; p < 0x800; p++) if (seen[p]) list[n++] = (u16)p;
    return n;
}
static u64 vu1_reach_hash(u32 e, const u16 *list, int n) {           /* same as vu1recomp.py region_hash() */
    u64 h = 0xCBF29CE484222325ull;
    h = (h ^ e) * 0x100000001B3ull;
    for (int i = 0; i < n; i++) { u64 w; memcpy(&w, rt_vu1_code + list[i] * 8, 8); h = (h ^ list[i]) * 0x100000001B3ull; h = (h ^ w) * 0x100000001B3ull; }
    return h;
}
/* the compiled routine for the code reachable from entry "e", matched by a hash of that code (so it only runs on exactly the code it was made from); 0 = interpret */
static vu1fn vu1_lookup(u32 e) {
    static u16 list[0x800]; int n = vu1_reach(e, list); u64 h = vu1_reach_hash(e, list, n);
    static int use = -1; if (use < 0) { const char *v = RT_ENV("DDRX_VUGEN"); use = !(v && v[0] == '0'); }   /* DDRX_VUGEN=0: interpret */
    for (int i = 0; vu1gen_table[i].fn; i++) if (vu1gen_table[i].hash == h) return use ? vu1gen_table[i].fn : 0;
    /* not compiled yet: save it so the next build.bat compiles it (vu1progs folder; it is your
     * disc's data and stays on this PC) */
    static u64 saved[256]; static int nsaved;
    for (int i = 0; i < nsaved; i++) if (saved[i] == h) return 0;
    if (nsaved < 256) saved[nsaved++] = h; else return 0;
    const char *dir = RT_ENV("DDRX_VU1PROGS"); if (!dir) dir = "vu1progs";
    vu1_mkdir(dir);
    char fn[512]; snprintf(fn, sizeof fn, "%s/r_%016llx.vur", dir, (unsigned long long)h);
    FILE *f = fopen(fn, "rb"); if (f) { fclose(f); return 0; }
    f = fopen(fn, "wb"); if (!f) return 0;
    u32 hd[3] = { 0x31525556u, e, (u32)n }; fwrite(hd, 4, 3, f);          /* "VUR1", entry pair, count */
    for (int i = 0; i < n; i++) { u32 rec[3]; rec[0] = list[i]; memcpy(&rec[1], rt_vu1_code + list[i] * 8, 8); fwrite(rec, 4, 3, f); }
    fclose(f);
    fprintf(stderr, "[vu1] new 3D routine saved (%016llx, %d instructions); run build.bat again to compile it\n", (unsigned long long)h, n);
    return 0;
}
static void vu1_interp(u32 pc, int ebit, int branch_pending, u32 branch_to);
static void vu1_dispatch(u32 pc) {                     /* compiled if we have it, else (or for the rest) interpreted */
    u32 e = (pc >> 3) & 0x7FF;
    if (!entry_done[e]) { entry_done[e] = 1; entry_fn[e] = vu1_lookup(e); }
    vu1_compiled = entry_fn[e];
    VI[0] = 0; vf[0].f[0] = vf[0].f[1] = vf[0].f[2] = 0; vf[0].f[3] = 1.0f;     /* VF00 is always (0,0,0,1) */
    if (!vu1_compiled) { vu1_interp(pc, 0, 0, 0); return; }
    vu1_h_exit = 0; vu1_compiled(pc);
    if (vu1_h_exit) vu1_interp(vu1_h_pc, vu1_h_eb, vu1_h_bp, vu1_h_bt);
}

/* pick compiled or interpreted for this entry (and with DDRX_VUCHECK run both and compare) */
static void vu1_run_(u32 pc) {
    sse_init();
    if (rt_vu1_code_dirty) { rt_vu1_code_dirty = 0; scan_code(); memset(dec, 0, sizeof dec); memset(entry_done, 0, sizeof entry_done); }
    static int check = -1; if (check < 0) check = RT_ENV("DDRX_VUCHECK") != 0;
    if (!check) { vu1_dispatch(pc); return; }
    {   /* test mode: run compiled (+ hand-over), keep its results, then the interpreter alone from
         * the same start, and compare everything (registers, memory, what it drew) */
        static u8 mem0[0x4000], mem1[0x4000]; static V4 vf0[32], vf1[32]; V4 acc0 = acc, acc1; u32 vi0[16], vi1[16];
        float I0 = I, Q0 = Q, P0 = P; u32 c0[4] = { clip, mac, status, R };
        memcpy(mem0, rt_vu1_mem, 0x4000); memcpy(vf0, vf, sizeof vf); memcpy(vi0, VI, 64);
        vu1_gif_mute = 1; vu1_gif_hash = 1; vu1_dispatch(pc); u64 g1 = vu1_gif_hash; vu1_gif_mute = 0;
        vu1fn used = vu1_compiled;
        memcpy(mem1, rt_vu1_mem, 0x4000); memcpy(vf1, vf, sizeof vf); acc1 = acc; memcpy(vi1, VI, 64);
        float I1 = I, Q1 = Q, P1 = P; u32 c1[4] = { clip, mac, status, R }, pc1 = rt_vu1_pc;
        memcpy(rt_vu1_mem, mem0, 0x4000); memcpy(vf, vf0, sizeof vf); acc = acc0; memcpy(VI, vi0, 64);
        I = I0; Q = Q0; P = P0; clip = c0[0]; mac = c0[1]; status = c0[2]; R = c0[3];
        VI[0] = 0; vf[0].f[0] = vf[0].f[1] = vf[0].f[2] = 0; vf[0].f[3] = 1.0f;
        vu1_gif_mute = 1; vu1_gif_hash = 1; vu1_interp(pc, 0, 0, 0); u64 g2 = vu1_gif_hash; vu1_gif_mute = 0;
        static long nchk, nbad; if (used) nchk++;
        const char *bad = memcmp(mem1, rt_vu1_mem, 0x4000) ? "memory" : memcmp(vf1, vf, sizeof vf) ? "vf" : memcmp(&acc1, &acc, 16) ? "acc" :
            memcmp(vi1, VI, 64) ? "vi" : g1 != g2 ? "drawing" : pc1 != rt_vu1_pc ? "pc" : c1[0] != clip ? "clip" : c1[1] != mac ? "mac" :
            c1[2] != status ? "status" : c1[3] != R ? "R" : memcmp(&Q1, &Q, 4) && Q1 == Q1 ? "Q" : memcmp(&P1, &P, 4) ? "P" : memcmp(&I1, &I, 4) ? "I" : 0;
        if (bad && used && nbad++ < 20) fprintf(stderr, "[vucheck] job at %04X: compiled differs from interpreter (%s)\n", pc, bad);
        if (used && nchk % 5000 == 0) fprintf(stderr, "[vucheck] %ld jobs checked, %ld differ\n", nchk, nbad);
        /* the interpreter's results are now in place; run once more for real (drawing) */
        memcpy(rt_vu1_mem, mem0, 0x4000); memcpy(vf, vf0, sizeof vf); acc = acc0; memcpy(VI, vi0, 64);
        I = I0; Q = Q0; P = P0; clip = c0[0]; mac = c0[1]; status = c0[2]; R = c0[3];
        VI[0] = 0; vf[0].f[0] = vf[0].f[1] = vf[0].f[2] = 0; vf[0].f[3] = 1.0f;
        vu1_interp(pc, 0, 0, 0); vu1_compiled = used;
    }
}
/* the interpreter: instruction pairs one after another, with the VU's delayed branches and the end bit */
static void vu1_interp(u32 pc, int ebit, int branch_pending, u32 branch_to) {

    static int lg = -1; if (lg < 0) lg = RT_ENV("DDRX_VULOG") != 0;
    if (lg) { static int k; if (k++ < 6) fprintf(stderr, "[vu1] run %04X top %03X itop %03X\n", pc, rt_vu1_top, rt_vu1_itop);
        if (k == 2) { FILE *f = fopen("/tmp/vu1mem.bin", "wb"); fwrite(rt_vu1_mem, 1, 0x4000, f); fclose(f);
                      f = fopen("/tmp/vu1code.bin", "wb"); fwrite(rt_vu1_code, 1, 0x4000, f); fclose(f); } }
    static int runno; runno++;
    static int trn = -2; if (trn == -2) trn = RT_ENV("DDRX_VUTRACE") ? atoi(RT_ENV("DDRX_VUTRACE")) : -1;
    int trace = trn == runno;
    for (long steps = 0; steps < 2000000; steps++) {
        pc &= 0x3FF8;
        u32 lo, up; memcpy(&lo, rt_vu1_code + pc, 4); memcpy(&up, rt_vu1_code + pc + 4, 4);
#ifdef VUHIST
        { extern void vuhist(u32, u32); vuhist(up, lo); }
#endif
        UpRes u; Dec *dc = &dec[pc >> 3];
        static int vudec = -1; if (vudec < 0) { const char *e = RT_ENV("DDRX_VUDEC"); vudec = !(e && e[0] == '0'); }
        if (!dc->ok) { dec_fill(dc, up, lo); if (!vudec) { dc->uk = 2; dc->lnop = 0; } }   /* DDRX_VUDEC=0: decode every time (old way) */
        if (up & 0x80000000u) memcpy(&I, &lo, 4);                           /* I bit: set I before the upper op reads it */
        if (dc->uk == 0) u.dst = -1;                                         /* NOP: nothing to do */
        else if (dc->uk == 1) up_fast(&u, up, dc->k, dc->tsel, dc->acc);
        if (up & 0x80000000u) { memcpy(&I, &lo, 4); if (dc->uk == 2) upper(up, &u); upper_commit(&u); }   /* I bit: lower is a float for I */
        else {
            if (dc->uk == 2) upper(up, &u);
            u32 tgt = 0; int taken = dc->lnop ? 0 : lower(lo, pc, &tgt);
            upper_commit(&u);
            if (taken) { branch_to = tgt; branch_pending = 2; }
        }
        VI[0] = 0; vf[0].f[0] = vf[0].f[1] = vf[0].f[2] = 0; vf[0].f[3] = 1.0f;
        if (trace) { fprintf(stderr, "[vut] %04X %08X %08X | vf%d=%g,%g,%g,%g vi1-6=%X %X %X %X %X %X\n", pc, up, lo, u.dst < 0 ? 0 : u.dst,
                     u.dst > 0 ? vf[u.dst].f[0] : 0, u.dst > 0 ? vf[u.dst].f[1] : 0, u.dst > 0 ? vf[u.dst].f[2] : 0, u.dst > 0 ? vf[u.dst].f[3] : 0,
                     VI[1], VI[2], VI[3], VI[4], VI[5], VI[6]);
                     fprintf(stderr, "      acc=%g,%g,%g,%g vf1=%g,%g,%g,%g vf9=%g,%g,%g,%g vf4=%g,%g,%g,%g\n", acc.f[0], acc.f[1], acc.f[2], acc.f[3],
                     vf[1].f[0], vf[1].f[1], vf[1].f[2], vf[1].f[3], vf[9].f[0], vf[9].f[1], vf[9].f[2], vf[9].f[3], vf[4].f[0], vf[4].f[1], vf[4].f[2], vf[4].f[3]); }
        int end_now = ebit;
        if (up & 0x40000000u) ebit = 1;                        /* E bit: stop after the next pair */
        if (end_now) { rt_vu1_pc = pc + 8; return; }
        if (branch_pending && --branch_pending == 0) pc = branch_to; else pc += 8;
    }
    fprintf(stderr, "[vu1] program at %04X did not end\n", pc);
}
