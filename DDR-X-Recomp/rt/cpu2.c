/* DDR X recomp runtime - COP0, VU0 macro mode (COP2) and MMI (128-bit integer) ops.
 * Encodings are the standard R5900 ones. Anything not done yet is logged once.
 */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>

extern int rt_verbose;
/* log an instruction this file doesn't do yet, once per different instruction word */
static void todo(const char *what, u32 w) {
    static u32 seen[256]; static int n;
    for (int i = 0; i < n; i++) if (seen[i] == w) return;
    if (n < 256) seen[n++] = w;
    fprintf(stderr, "[cpu] TODO %s %08X\n", what, w);
}

/* ------------------------------------------------------------ COP0 */
static u32 cop0[32] = { [12] = 0x70030C13, [15] = 0x2E20 };   /* Status, PRId */
static u64 count_base;
/* COP0 (system control) instructions: reads and writes of its registers (the cycle counter just moves on a little each read), interrupt enable / disable, and the rest ignored */
void rt_cop0(Ctx *c, u32 w, u32 pc) {
    u32 rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31;
    if (rs == 0) { u32 v = rd == 9 ? (u32)(count_base += 300) : cop0[rd]; if (rt) c->r[rt] = (u64)(s64)(s32)v; return; }  /* mfc0 */
    if (rs == 4) { cop0[rd] = (u32)c->r[rt]; return; }                              /* mtc0 */
    if (rs == 16) {
        u32 fn = w & 63;
        if (fn == 0x38) { cop0[12] |= 0x10000; return; }   /* EI */
        if (fn == 0x39) { cop0[12] &= ~0x10000u; return; } /* DI */
        if (fn == 0x18) { todo("ERET", w); return; }
        if (fn == 0x02 || fn == 0x06 || fn == 0x08 || fn == 0x01) return;   /* TLB ops: nothing to do */
    }
    todo("cop0", w);
}
int rt_cpcond0(Ctx *c) { return 1; }   /* "DMA finished" */
int rt_cpcond2(Ctx *c) { return 0; }   /* "VU0 not busy" */

/* ------------------------------------------------------------ VU0 data moves */
void rt_lqc2(Ctx *c, int vf, u32 a) { a &= ~15u; if (vf) for (int i = 0; i < 4; i++) c->vfi[vf][i] = MR32(a + 4*i); }
/* SQC2: store a VU0 float register to memory (address rounded down to 16) */
void rt_sqc2(Ctx *c, int vf, u32 a) { a &= ~15u; for (int i = 0; i < 4; i++) MW32(a + 4*i, c->vfi[vf][i]); }
/* QMFC2 / QMTC2: copy all 128 bits between a VU0 float register and a CPU register (VF0 and r0 can't be written) */
void rt_qmfc2(Ctx *c, int rt, int vf) {
    if (!rt) return;
    c->r[rt] = c->vfi[vf][0] | ((u64)c->vfi[vf][1] << 32);
    c->rh[rt] = c->vfi[vf][2] | ((u64)c->vfi[vf][3] << 32);
}
/* QMTC2: copy a 128-bit EE register into a VU0 float register (vf0 stays 0,0,0,1) */
void rt_qmtc2(Ctx *c, int rt, int vf) {
    if (!vf) return;
    u64 lo = rt ? c->r[rt] : 0, hi = rt ? c->rh[rt] : 0;
    c->vfi[vf][0] = (u32)lo; c->vfi[vf][1] = (u32)(lo >> 32); c->vfi[vf][2] = (u32)hi; c->vfi[vf][3] = (u32)(hi >> 32);
}
/* CFC2 / CTC2: read / write a VU0 control register - 0-15 the integer registers, 16 status, 17 MAC flags, 18 clip flags */
void rt_cfc2(Ctx *c, int rt, int id) {
    u32 v = 0;
    if (id < 16) v = c->vi[id];
    else if (id == 16) v = c->vu_status; else if (id == 17) v = c->vu_mac; else if (id == 18) v = c->vu_clip;
    else if (id == 22) memcpy(&v, &c->q, 4);
    else if (id == 23) memcpy(&v, &c->p, 4);
    if (rt) c->r[rt] = (u64)(s64)(s32)v;
}
/* CTC2: write one of VU0's integer/control registers from an EE register */
void rt_ctc2(Ctx *c, int rt, int id) {
    u32 v = (u32)c->r[rt];
    if (id > 0 && id < 16) c->vi[id] = (u16)v;
    else if (id == 16) c->vu_status = (c->vu_status & 0x3F) | (v & 0xFC0);   /* only the sticky flags can be written */
    else if (id == 18) c->vu_clip = v;
    else if (id == 22) memcpy(&c->q, &v, 4);
    else if (id == 27) todo("vcallms via ctc2 CMSAR", v);
}

/* ------------------------------------------------------------ VU0 macro arithmetic
 * Lower 6 bits pick the op, bits 21-24 are the x,y,z,w field mask. */
#define FX(w) (((w) >> 24) & 1)
#define FY(w) (((w) >> 23) & 1)
#define FZ(w) (((w) >> 22) & 1)
#define FW(w) (((w) >> 21) & 1)
/* is x / y / z / w (i = 0-3) selected by the instruction's 4 "dest" bits / the PS2's float clamp */
static inline int fld(u32 w, int i) { return (w >> (24 - i)) & 1; }
/* VU floats never go to inf/NaN - they clamp. Shorthand for that. */
static inline float vc(float x) { return fclamp(x); }
/* one VU0 macro-mode instruction (COP2): vector add / subtract / multiply / multiply-add with their broadcast forms, min / max, conversions, divide / square root, clip, integer ops */
void rt_vu0(Ctx *c, u32 w) {
    c->vf[0][0] = c->vf[0][1] = c->vf[0][2] = 0; c->vf[0][3] = 1.0f;      /* VF00 is always (0,0,0,1) */
    int ft = (w >> 16) & 31, fs = (w >> 11) & 31, fd = (w >> 6) & 31, fn = w & 63, bc = w & 3;
    float (*V)[4] = c->vf;
    float t[4];
    /* MAC and status flags, as VU1 has: zero / sign per written field, plus the sticky copies
     * (status bits 6, 7) that stay set until the game clears them. The game's screen-clip test
     * (sceVu0ClipScreen at 0011FAD8: clear status, two VSUBs, read the sticky bits) needs them;
     * without them it always answered "on screen". A result sent to VF00 still sets the flags.
     * MAX / MINI don't touch the flags (DSTN). */
    #define FLAGS(mask) do { u32 m_ = 0; for (int i = 0; i < 4; i++) if (((mask) >> (3 - i)) & 1) { if (t[i] == 0.0f) m_ |= 1u << (3 - i); if (signbit(t[i])) m_ |= 1u << (7 - i); } \
        c->vu_mac = m_; u32 f_ = ((m_ & 15) ? 1 : 0) | ((m_ & 0xF0) ? 2 : 0); c->vu_status = (c->vu_status & 0xFC0) | f_ | (f_ << 6); } while (0)
    #define DSTN(expr) do { for (int i = 0; i < 4; i++) if (fld(w, i)) t[i] = vc(expr); for (int i = 0; i < 4; i++) if (fld(w, i) && fd) V[fd][i] = t[i]; } while (0)
    #define DST(expr) do { DSTN(expr); FLAGS((w >> 21) & 15); } while (0)
    #define ACC(expr) do { for (int i = 0; i < 4; i++) if (fld(w, i)) t[i] = vc(expr); for (int i = 0; i < 4; i++) if (fld(w, i)) c->vacc[i] = t[i]; FLAGS((w >> 21) & 15); } while (0)
    if (fn < 0x3C) {
        switch (fn) {
        case 0x00: case 0x01: case 0x02: case 0x03: DST(V[fs][i] + V[ft][bc]); return;          /* VADDbc */
        case 0x04: case 0x05: case 0x06: case 0x07: DST(V[fs][i] - V[ft][bc]); return;          /* VSUBbc */
        case 0x08: case 0x09: case 0x0A: case 0x0B: DST(c->vacc[i] + V[fs][i] * V[ft][bc]); return; /* VMADDbc */
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: DST(c->vacc[i] - V[fs][i] * V[ft][bc]); return; /* VMSUBbc */
        case 0x10: case 0x11: case 0x12: case 0x13: DSTN(fmaxf(V[fs][i], V[ft][bc])); return;   /* VMAXbc */
        case 0x14: case 0x15: case 0x16: case 0x17: DSTN(fminf(V[fs][i], V[ft][bc])); return;   /* VMINIbc */
        case 0x18: case 0x19: case 0x1A: case 0x1B: DST(V[fs][i] * V[ft][bc]); return;          /* VMULbc */
        case 0x1C: DST(V[fs][i] * c->q); return;                                                  /* VMULq */
        case 0x1D: DST(fmaxf(V[fs][i], c->vi[0] ? 0 : V[fs][i])); todo("VMAXi", w); return;
        case 0x1E: DST(V[fs][i] * 0); todo("VMULi", w); return;
        case 0x1F: todo("VMINIi", w); return;
        case 0x20: DST(V[fs][i] + c->q); return;                                                  /* VADDq */
        case 0x21: DST(c->vacc[i] + V[fs][i] * c->q); return;                                     /* VMADDq */
        case 0x24: DST(V[fs][i] - c->q); return;                                                  /* VSUBq */
        case 0x25: DST(c->vacc[i] - V[fs][i] * c->q); return;                                     /* VMSUBq */
        case 0x28: DST(V[fs][i] + V[ft][i]); return;                                              /* VADD */
        case 0x29: DST(c->vacc[i] + V[fs][i] * V[ft][i]); return;                                 /* VMADD */
        case 0x2A: DST(V[fs][i] * V[ft][i]); return;                                              /* VMUL */
        case 0x2B: DSTN(fmaxf(V[fs][i], V[ft][i])); return;                                       /* VMAX */
        case 0x2C: DST(V[fs][i] - V[ft][i]); return;                                              /* VSUB */
        case 0x2D: DST(c->vacc[i] - V[fs][i] * V[ft][i]); return;                                 /* VMSUB */
        case 0x2E: {                                                                               /* VOPMSUB */
            float a[3] = { V[fs][1]*V[ft][2], V[fs][2]*V[ft][0], V[fs][0]*V[ft][1] };
            for (int i = 0; i < 3; i++) t[i] = vc(c->vacc[i] - a[i]);
            for (int i = 0; i < 3; i++) if (fd) V[fd][i] = t[i];
            FLAGS(0xE); return; }
        case 0x2F: DSTN(fminf(V[fs][i], V[ft][i])); return;                                       /* VMINI */
        case 0x30: c->vi[fd & 15] = c->vi[fs & 15] + c->vi[ft & 15]; c->vi[0] = 0; return;                   /* VIADD (VI00 stays 0) */
        case 0x31: c->vi[fd & 15] = c->vi[fs & 15] - c->vi[ft & 15]; c->vi[0] = 0; return;                   /* VISUB */
        case 0x32: c->vi[ft & 15] = c->vi[fs & 15] + (((s32)(w << 21)) >> 27); c->vi[0] = 0; return;        /* VIADDI */
        case 0x34: c->vi[fd & 15] = c->vi[fs & 15] & c->vi[ft & 15]; c->vi[0] = 0; return;                   /* VIAND */
        case 0x35: c->vi[fd & 15] = c->vi[fs & 15] | c->vi[ft & 15]; c->vi[0] = 0; return;                   /* VIOR */
        case 0x38: todo("VCALLMS (VU0 microprogram)", w); return;
        case 0x39: todo("VCALLMSR (VU0 microprogram)", w); return;
        }
        todo("vu0 op", w); return;
    }
    /* special2 table: fn 0x3C-0x3F, op in bits 6-10 + low 2 bits */
    int op2 = ((w >> 4) & 0x7C) | (w & 3);
    switch (op2) {
    case 0x00: case 0x01: case 0x02: case 0x03: ACC(V[fs][i] + V[ft][bc]); return;     /* VADDAbc */
    case 0x04: case 0x05: case 0x06: case 0x07: ACC(V[fs][i] - V[ft][bc]); return;     /* VSUBAbc */
    case 0x08: case 0x09: case 0x0A: case 0x0B: ACC(c->vacc[i] + V[fs][i] * V[ft][bc]); return; /* VMADDAbc */
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: ACC(c->vacc[i] - V[fs][i] * V[ft][bc]); return; /* VMSUBAbc */
    case 0x10: for (int i = 0; i < 4; i++) if (fld(w, i) && ft) V[ft][i] = (float)c->vfi[fs][i] * 0 + (float)(s32)c->vfi[fs][i]; return; /* VITOF0 */
    case 0x11: for (int i = 0; i < 4; i++) if (fld(w, i) && ft) V[ft][i] = (float)(s32)c->vfi[fs][i] / 16.0f; return;  /* VITOF4 */
    case 0x12: for (int i = 0; i < 4; i++) if (fld(w, i) && ft) V[ft][i] = (float)(s32)c->vfi[fs][i] / 4096.0f; return;  /* VITOF12 */
    case 0x13: for (int i = 0; i < 4; i++) if (fld(w, i) && ft) V[ft][i] = (float)(s32)c->vfi[fs][i] / 32768.0f; return; /* VITOF15 */
    case 0x14: for (int i = 0; i < 4; i++) if (fld(w, i) && ft) c->vfi[ft][i] = (u32)rt_cvtw(V[fs][i]); return;          /* VFTOI0 */
    case 0x15: for (int i = 0; i < 4; i++) if (fld(w, i) && ft) c->vfi[ft][i] = (u32)rt_cvtw(V[fs][i] * 16.0f); return;  /* VFTOI4 */
    case 0x16: for (int i = 0; i < 4; i++) if (fld(w, i) && ft) c->vfi[ft][i] = (u32)rt_cvtw(V[fs][i] * 4096.0f); return; /* VFTOI12 */
    case 0x17: for (int i = 0; i < 4; i++) if (fld(w, i) && ft) c->vfi[ft][i] = (u32)rt_cvtw(V[fs][i] * 32768.0f); return;/* VFTOI15 */
    case 0x18: case 0x19: case 0x1A: case 0x1B: ACC(V[fs][i] * V[ft][bc]); return;     /* VMULAbc */
    case 0x1C: ACC(V[fs][i] * c->q); return;                                            /* VMULAq */
    case 0x1D: for (int i = 0; i < 4; i++) if (fld(w, i) && ft) V[ft][i] = fabsf(V[fs][i]); return; /* VABS */
    case 0x1F: {                                                                          /* VCLIPw */
        float l = fabsf(V[ft][3]); u32 f = 0;
        if (V[fs][0] > l) f |= 1; if (V[fs][0] < -l) f |= 2; if (V[fs][1] > l) f |= 4;
        if (V[fs][1] < -l) f |= 8; if (V[fs][2] > l) f |= 16; if (V[fs][2] < -l) f |= 32;
        c->vu_clip = ((c->vu_clip << 6) | f) & 0xFFFFFF; return; }
    case 0x20: ACC(V[fs][i] + c->q); return;
    case 0x21: ACC(c->vacc[i] + V[fs][i] * c->q); return;
    case 0x28: ACC(V[fs][i] + V[ft][i]); return;                                        /* VADDA */
    case 0x29: ACC(c->vacc[i] + V[fs][i] * V[ft][i]); return;                           /* VMADDA */
    case 0x2A: ACC(V[fs][i] * V[ft][i]); return;                                        /* VMULA */
    case 0x2C: ACC(V[fs][i] - V[ft][i]); return;                                        /* VSUBA */
    case 0x2D: ACC(c->vacc[i] - V[fs][i] * V[ft][i]); return;                           /* VMSUBA */
    case 0x2E: t[0] = vc(V[fs][1]*V[ft][2]); t[1] = vc(V[fs][2]*V[ft][0]); t[2] = vc(V[fs][0]*V[ft][1]);
               for (int i = 0; i < 3; i++) c->vacc[i] = t[i]; FLAGS(0xE); return;      /* VOPMULA */
    case 0x2F: case 0x2B: return;                                                       /* VNOP */
    case 0x30: for (int i = 0; i < 4; i++) if (fld(w, i) && ft) V[ft][i] = V[fs][i]; return;          /* VMOVE */
    case 0x31: { float s[4] = { V[fs][1], V[fs][2], V[fs][3], V[fs][0] };
                 for (int i = 0; i < 4; i++) if (fld(w, i) && ft) V[ft][i] = s[i]; return; }           /* VMR32 */
    case 0x34: { int is = fs & 15, it = ft & 15;                                                         /* VLQI */
                 for (int i = 0; i < 4; i++) if (fld(w, i) && ft) c->vfi[ft][i] = MR32((u32)c->vi[is] * 16 + 0x11000000 + 4*i) , (void)it;
                 if (is) c->vi[is]++; todo("VLQI from VU0 mem", w); return; }
    case 0x35: todo("VSQI", w); return;
    case 0x36: todo("VLQD", w); return;
    case 0x37: todo("VSQD", w); return;
    case 0x38: {                                                                          /* VDIV Q = fs.fsf / ft.ftf */
        int fsf = (w >> 21) & 3, ftf = (w >> 23) & 3; float d = V[ft][ftf];
        c->q = d == 0 ? 3.4028235e38f : vc(V[fs][fsf] / d); return; }
    case 0x39: { int ftf = (w >> 23) & 3; c->q = sqrtf(fabsf(V[ft][ftf])); return; }      /* VSQRT */
    case 0x3A: { int fsf = (w >> 21) & 3, ftf = (w >> 23) & 3; float d = sqrtf(fabsf(V[ft][ftf]));
                 c->q = d == 0 ? 3.4028235e38f : vc(V[fs][fsf] / d); return; }           /* VRSQRT */
    case 0x3B: return;                                                                    /* VWAITQ */
    case 0x3C: { int it = ft & 15, is = fs & 15; if (it) c->vi[it] = (u16)c->vfi[fs][(w >> 21) & 3]; (void)is; return; } /* VMTIR */
    case 0x3D: { int is = fs & 15; for (int i = 0; i < 4; i++) if (fld(w, i) && ft) c->vfi[ft][i] = (u32)(s32)(s16)c->vi[is]; return; } /* VMFIR */
    case 0x3E: todo("VILWR", w); return;
    case 0x3F: todo("VISWR", w); return;
    }
    todo("vu0 special2", w);
}

/* ------------------------------------------------------------ MMI (128-bit integer) */
typedef union { u64 d[2]; u32 w[4]; u16 h[8]; u8 b[16]; s32 sw[4]; s16 sh[8]; s8 sb[16]; } Q;
/* MMI helpers: get / put a whole 128-bit register (r0 reads 0 and can't be written), saturate to 32 / 16 bits */
static inline Q G(Ctx *c, int n) { Q q; q.d[0] = n ? c->r[n] : 0; q.d[1] = n ? c->rh[n] : 0; return q; }
/* little helpers for the 128-bit MMI ops below: store a result (skipping $zero), saturate to 32 / 16 bits */
static inline void P(Ctx *c, int n, Q q) { if (n) { c->r[n] = q.d[0]; c->rh[n] = q.d[1]; } }
static inline s32 sat32(s64 x) { return x > 0x7FFFFFFF ? 0x7FFFFFFF : x < -0x80000000LL ? (s32)0x80000000 : (s32)x; }
static inline s16 sat16(s32 x) { return x > 32767 ? 32767 : x < -32768 ? -32768 : x; }

/* one MMI instruction (the EE's 128-bit integer set): parallel add / subtract / compare / shift / pack / extend / multiply, plus MULT1 / DIV1 / MADD and the second LO / HI pair */
void rt_mmi(Ctx *c, u32 w) {
    int rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, sa = (w >> 6) & 31, fn = w & 63;
    Q a = G(c, rs), b = G(c, rt), d; memset(&d, 0, sizeof d);
    switch (fn) {
    case 0x00: case 0x20: {                                         /* MADD / MADD1 */
        u64 *lo = (fn & 0x20) ? &c->lo1 : &c->lo, *hi = (fn & 0x20) ? &c->hi1 : &c->hi;   /* only the ...1 forms (bit 5) use LO1/HI1; plain MADDU (fn 1) used to land there too */
        s64 acc = (s64)(((u64)(u32)*hi << 32) | (u32)*lo) + (s64)(s32)a.w[0] * (s32)b.w[0];
        *lo = (u64)(s64)(s32)acc; *hi = (u64)(s64)(s32)(acc >> 32); if (rd) c->r[rd] = *lo; return; }
    case 0x01: case 0x21: {                                         /* MADDU / MADDU1 */
        u64 *lo = (fn & 0x20) ? &c->lo1 : &c->lo, *hi = (fn & 0x20) ? &c->hi1 : &c->hi;   /* only the ...1 forms (bit 5) use LO1/HI1; plain MADDU (fn 1) used to land there too */
        u64 acc = (((u64)(u32)*hi << 32) | (u32)*lo) + (u64)a.w[0] * b.w[0];
        *lo = (u64)(s64)(s32)acc; *hi = (u64)(s64)(s32)(acc >> 32); if (rd) c->r[rd] = *lo; return; }
    case 0x04: for (int i = 0; i < 2; i++) { u32 x = a.w[i]; int n = 0; u32 s = x >> 31;
                 for (int k = 30; k >= 0 && ((x >> k) & 1) == s; k--) n++; d.w[i] = n; }
               if (rd) c->r[rd] = d.d[0]; return;                   /* PLZCW */
    case 0x34: for (int i = 0; i < 8; i++) d.h[i] = b.h[i] << (sa & 15); P(c, rd, d); return;           /* PSLLH */
    case 0x36: for (int i = 0; i < 8; i++) d.h[i] = b.h[i] >> (sa & 15); P(c, rd, d); return;           /* PSRLH */
    case 0x37: for (int i = 0; i < 8; i++) d.sh[i] = b.sh[i] >> (sa & 15); P(c, rd, d); return;         /* PSRAH */
    case 0x3C: for (int i = 0; i < 4; i++) d.w[i] = b.w[i] << sa; P(c, rd, d); return;                  /* PSLLW */
    case 0x3E: for (int i = 0; i < 4; i++) d.w[i] = b.w[i] >> sa; P(c, rd, d); return;                  /* PSRLW */
    case 0x3F: for (int i = 0; i < 4; i++) d.sw[i] = b.sw[i] >> sa; P(c, rd, d); return;                /* PSRAW */
    case 0x30: switch (sa) {                                                                            /* PMFHL */
        case 0: d.w[0] = (u32)c->lo; d.w[1] = (u32)c->hi; d.w[2] = (u32)c->lo1; d.w[3] = (u32)c->hi1; P(c, rd, d); return;
        case 1: d.w[0] = (u32)(c->lo >> 32); d.w[1] = (u32)(c->hi >> 32); d.w[2] = (u32)(c->lo1 >> 32); d.w[3] = (u32)(c->hi1 >> 32); P(c, rd, d); return;
        } break;
    case 0x08: switch (sa) {                                        /* MMI0 */
        case 0x00: for (int i = 0; i < 4; i++) d.w[i] = a.w[i] + b.w[i]; P(c, rd, d); return;           /* PADDW */
        case 0x01: for (int i = 0; i < 4; i++) d.w[i] = a.w[i] - b.w[i]; P(c, rd, d); return;           /* PSUBW */
        case 0x02: for (int i = 0; i < 4; i++) d.w[i] = a.sw[i] > b.sw[i] ? ~0u : 0; P(c, rd, d); return; /* PCGTW */
        case 0x03: for (int i = 0; i < 4; i++) d.sw[i] = a.sw[i] > b.sw[i] ? a.sw[i] : b.sw[i]; P(c, rd, d); return; /* PMAXW */
        case 0x04: for (int i = 0; i < 8; i++) d.h[i] = a.h[i] + b.h[i]; P(c, rd, d); return;           /* PADDH */
        case 0x05: for (int i = 0; i < 8; i++) d.h[i] = a.h[i] - b.h[i]; P(c, rd, d); return;           /* PSUBH */
        case 0x06: for (int i = 0; i < 8; i++) d.h[i] = a.sh[i] > b.sh[i] ? 0xFFFF : 0; P(c, rd, d); return; /* PCGTH */
        case 0x07: for (int i = 0; i < 8; i++) d.sh[i] = a.sh[i] > b.sh[i] ? a.sh[i] : b.sh[i]; P(c, rd, d); return; /* PMAXH */
        case 0x08: for (int i = 0; i < 16; i++) d.b[i] = a.b[i] + b.b[i]; P(c, rd, d); return;         /* PADDB */
        case 0x09: for (int i = 0; i < 16; i++) d.b[i] = a.b[i] - b.b[i]; P(c, rd, d); return;         /* PSUBB */
        case 0x0A: for (int i = 0; i < 16; i++) d.b[i] = a.sb[i] > b.sb[i] ? 0xFF : 0; P(c, rd, d); return; /* PCGTB */
        case 0x10: for (int i = 0; i < 4; i++) d.sw[i] = sat32((s64)a.sw[i] + b.sw[i]); P(c, rd, d); return; /* PADDSW */
        case 0x11: for (int i = 0; i < 4; i++) d.sw[i] = sat32((s64)a.sw[i] - b.sw[i]); P(c, rd, d); return; /* PSUBSW */
        case 0x12: d.w[0] = b.w[0]; d.w[1] = a.w[0]; d.w[2] = b.w[1]; d.w[3] = a.w[1]; P(c, rd, d); return; /* PEXTLW */
        case 0x13: d.w[0] = b.w[0]; d.w[1] = b.w[2]; d.w[2] = a.w[0]; d.w[3] = a.w[2]; P(c, rd, d); return; /* PPACW */
        case 0x14: for (int i = 0; i < 8; i++) d.sh[i] = sat16(a.sh[i] + b.sh[i]); P(c, rd, d); return; /* PADDSH */
        case 0x15: for (int i = 0; i < 8; i++) d.sh[i] = sat16(a.sh[i] - b.sh[i]); P(c, rd, d); return; /* PSUBSH */
        case 0x16: for (int i = 0; i < 4; i++) { d.h[2*i] = b.h[i]; d.h[2*i+1] = a.h[i]; } P(c, rd, d); return; /* PEXTLH */
        case 0x17: for (int i = 0; i < 4; i++) { d.h[i] = b.h[2*i]; d.h[i+4] = a.h[2*i]; } P(c, rd, d); return; /* PPACH */
        case 0x1A: for (int i = 0; i < 8; i++) { d.b[2*i] = b.b[i]; d.b[2*i+1] = a.b[i]; } P(c, rd, d); return; /* PEXTLB */
        case 0x1B: for (int i = 0; i < 8; i++) { d.b[i] = b.b[2*i]; d.b[i+8] = a.b[2*i]; } P(c, rd, d); return; /* PPACB */
        } break;
    case 0x28: switch (sa) {                                        /* MMI1 */
        case 0x01: for (int i = 0; i < 4; i++) d.sw[i] = b.sw[i] < 0 ? (b.sw[i] == (s32)0x80000000 ? 0x7FFFFFFF : -b.sw[i]) : b.sw[i]; P(c, rd, d); return; /* PABSW */
        case 0x02: for (int i = 0; i < 4; i++) d.w[i] = a.w[i] == b.w[i] ? ~0u : 0; P(c, rd, d); return; /* PCEQW */
        case 0x03: for (int i = 0; i < 4; i++) d.sw[i] = a.sw[i] < b.sw[i] ? a.sw[i] : b.sw[i]; P(c, rd, d); return; /* PMINW */
        case 0x06: for (int i = 0; i < 8; i++) d.h[i] = a.h[i] == b.h[i] ? 0xFFFF : 0; P(c, rd, d); return; /* PCEQH */
        case 0x07: for (int i = 0; i < 8; i++) d.sh[i] = a.sh[i] < b.sh[i] ? a.sh[i] : b.sh[i]; P(c, rd, d); return; /* PMINH */
        case 0x0A: for (int i = 0; i < 16; i++) d.b[i] = a.b[i] == b.b[i] ? 0xFF : 0; P(c, rd, d); return; /* PCEQB */
        case 0x10: for (int i = 0; i < 4; i++) { u64 x = (u64)a.w[i] + b.w[i]; d.w[i] = x > 0xFFFFFFFFull ? ~0u : (u32)x; } P(c, rd, d); return; /* PADDUW */
        case 0x11: for (int i = 0; i < 4; i++) d.w[i] = a.w[i] > b.w[i] ? a.w[i] - b.w[i] : 0; P(c, rd, d); return; /* PSUBUW */
        case 0x12: d.w[0] = b.w[2]; d.w[1] = a.w[2]; d.w[2] = b.w[3]; d.w[3] = a.w[3]; P(c, rd, d); return; /* PEXTUW */
        case 0x14: for (int i = 0; i < 8; i++) { u32 x = a.h[i] + b.h[i]; d.h[i] = x > 0xFFFF ? 0xFFFF : x; } P(c, rd, d); return; /* PADDUH */
        case 0x15: for (int i = 0; i < 8; i++) d.h[i] = a.h[i] > b.h[i] ? a.h[i] - b.h[i] : 0; P(c, rd, d); return; /* PSUBUH */
        case 0x16: for (int i = 0; i < 4; i++) { d.h[2*i] = b.h[i+4]; d.h[2*i+1] = a.h[i+4]; } P(c, rd, d); return; /* PEXTUH */
        case 0x18: for (int i = 0; i < 16; i++) { u32 x = a.b[i] + b.b[i]; d.b[i] = x > 255 ? 255 : x; } P(c, rd, d); return; /* PADDUB */
        case 0x19: for (int i = 0; i < 16; i++) d.b[i] = a.b[i] > b.b[i] ? a.b[i] - b.b[i] : 0; P(c, rd, d); return; /* PSUBUB */
        case 0x1A: for (int i = 0; i < 8; i++) { d.b[2*i] = b.b[i+8]; d.b[2*i+1] = a.b[i+8]; } P(c, rd, d); return; /* PEXTUB */
        case 0x1B: { u8 cat[32]; memcpy(cat, b.b, 16); memcpy(cat + 16, a.b, 16);                     /* QFSRV */
                     memcpy(d.b, cat + (c->sa & 15), 16); P(c, rd, d); return; }
        } break;
    case 0x09: switch (sa) {                                        /* MMI2 */
        case 0x02: for (int i = 0; i < 2; i++) d.d[i] = (u64)(s64)(s32)(b.w[2*i] << (a.w[2*i] & 31)); P(c, rd, d); return; /* PSLLVW */
        case 0x03: for (int i = 0; i < 2; i++) d.d[i] = (u64)(s64)(s32)(b.w[2*i] >> (a.w[2*i] & 31)); P(c, rd, d); return; /* PSRLVW */
        case 0x08: d.d[0] = c->hi; d.d[1] = c->hi1; P(c, rd, d); return;                               /* PMFHI */
        case 0x09: d.d[0] = c->lo; d.d[1] = c->lo1; P(c, rd, d); return;                               /* PMFLO */
        case 0x0A: for (int i = 0; i < 4; i++) { d.h[2*i] = b.h[i]; d.h[2*i+1] = a.h[i+4]; } P(c, rd, d); return; /* PINTH */
        case 0x0C: { s64 p0 = (s64)a.sw[0] * b.sw[0], p1 = (s64)a.sw[2] * b.sw[2];                       /* PMULTW */
                     c->lo = (u64)(s64)(s32)p0; c->hi = (u64)(s64)(s32)(p0 >> 32); c->lo1 = (u64)(s64)(s32)p1; c->hi1 = (u64)(s64)(s32)(p1 >> 32);
                     d.d[0] = (u64)p0; d.d[1] = (u64)p1; P(c, rd, d); return; }
        case 0x0E: d.d[0] = b.d[0]; d.d[1] = a.d[0]; P(c, rd, d); return;                              /* PCPYLD */
        case 0x12: d.d[0] = a.d[0] & b.d[0]; d.d[1] = a.d[1] & b.d[1]; P(c, rd, d); return;           /* PAND */
        case 0x13: d.d[0] = a.d[0] ^ b.d[0]; d.d[1] = a.d[1] ^ b.d[1]; P(c, rd, d); return;           /* PXOR */
        case 0x1A: d = b; d.h[0] = b.h[2]; d.h[2] = b.h[0]; d.h[4] = b.h[6]; d.h[6] = b.h[4]; P(c, rd, d); return; /* PEXEH */
        case 0x1B: for (int i = 0; i < 4; i++) { d.h[i] = b.h[3-i]; d.h[i+4] = b.h[7-i]; } P(c, rd, d); return; /* PREVH */
        case 0x1E: d = b; d.w[0] = b.w[2]; d.w[2] = b.w[0]; P(c, rd, d); return;                       /* PEXEW */
        case 0x1F: d.w[0] = b.w[1]; d.w[1] = b.w[2]; d.w[2] = b.w[0]; d.w[3] = b.w[3]; P(c, rd, d); return; /* PROT3W */
        } break;
    case 0x29: switch (sa) {                                        /* MMI3 */
        case 0x03: for (int i = 0; i < 2; i++) d.d[i] = (u64)(s64)(b.sw[2*i] >> (a.w[2*i] & 31)); P(c, rd, d); return; /* PSRAVW */
        case 0x08: c->hi = a.d[0]; c->hi1 = a.d[1]; return;                                            /* PMTHI */
        case 0x09: c->lo = a.d[0]; c->lo1 = a.d[1]; return;                                            /* PMTLO */
        case 0x0A: for (int i = 0; i < 4; i++) { d.h[2*i] = b.h[2*i]; d.h[2*i+1] = a.h[2*i]; } P(c, rd, d); return; /* PINTEH */
        case 0x0C: { u64 p0 = (u64)a.w[0] * b.w[0], p1 = (u64)a.w[2] * b.w[2];                          /* PMULTUW */
                     c->lo = (u64)(s64)(s32)p0; c->hi = (u64)(s64)(s32)(p0 >> 32); c->lo1 = (u64)(s64)(s32)p1; c->hi1 = (u64)(s64)(s32)(p1 >> 32);
                     d.d[0] = p0; d.d[1] = p1; P(c, rd, d); return; }
        case 0x0E: d.d[0] = a.d[1]; d.d[1] = b.d[1]; P(c, rd, d); return;                              /* PCPYUD */
        case 0x12: d.d[0] = a.d[0] | b.d[0]; d.d[1] = a.d[1] | b.d[1]; P(c, rd, d); return;           /* POR */
        case 0x13: d.d[0] = ~(a.d[0] | b.d[0]); d.d[1] = ~(a.d[1] | b.d[1]); P(c, rd, d); return;     /* PNOR */
        case 0x1A: d = b; d.h[1] = b.h[2]; d.h[2] = b.h[1]; d.h[5] = b.h[6]; d.h[6] = b.h[5]; P(c, rd, d); return; /* PEXCH */
        case 0x1B: for (int i = 0; i < 4; i++) { d.h[i] = b.h[0]; d.h[i+4] = b.h[4]; } P(c, rd, d); return; /* PCPYH */
        case 0x1E: d = b; d.w[1] = b.w[2]; d.w[2] = b.w[1]; P(c, rd, d); return;                       /* PEXCW */
        } break;
    }
    todo("mmi", w);
}
