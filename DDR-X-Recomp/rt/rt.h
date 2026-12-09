/* DDR X recomp runtime: what the recompiled game code expects from "the PS2".
 * Nothing here comes from the game; the game's code and data
 * are read from the player's own SLUS_217.67 at build/run time. */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
typedef int8_t s8; typedef int16_t s16; typedef int32_t s32; typedef int64_t s64;

/* One EE register file. GPRs are 128-bit on the PS2: r[] holds the low 64 bits
 * (what normal instructions use), rh[] the high 64 bits (lq/sq and MMI). */
typedef struct Ctx {
    u64 r[32];
    u64 rh[32];
    u64 hi, lo, hi1, lo1;          /* LO/HI pipeline 0 and 1 (mult1/div1) */
    u32 sa;                        /* shift amount register (qfsrv) */
    union { float f[32]; u32 fi[32]; };   /* COP1 */
    float facc; u32 fcr31;
    /* VU0 in macro mode (COP2) */
    union { float vf[32][4]; u32 vfi[32][4]; };
    u16 vi[16];
    float vacc[4]; float q, p;
    u32 vu_status, vu_mac, vu_clip;
    int thread;                    /* runtime thread id that owns this ctx */
} Ctx;

typedef void (*GuestFn)(Ctx *);
typedef struct { u32 addr; GuestFn fn; } FnEntry;
/* overlays (DATA00-02.BIN: Options, Information, Workout; see recomp.py section 5): one
 * function table per overlay, picked by the id the loaded overlay carries in memory */
typedef struct { u32 id, base, end; const FnEntry *fns; const int *count; } OvlEntry;
extern const OvlEntry rt_ovl_table[]; extern const int rt_ovl_count;
int rt_br_ap_human(Ctx *c, int cond), rt_br_ap_press(Ctx *c, int cond), rt_br_ap_skip(Ctx *c, int cond), rt_br_ap_hold(Ctx *c, int cond);
extern int rt_opt_autoplay, rt_opt_ap_share[5];   /* rt.c: PC options Autoplay */
int rt_br_el_judge(Ctx *c, int cond); extern int rt_opt_earlylate, rt_el_kind[2]; extern u64 rt_el_until[2];   /* rt.c: EARLY / LATE */
u32 rt_read_center(u32 a, u32 v); extern int rt_opt_center;   /* rt.c: centre the arrows for one player */
void rt_enter_rec(Ctx *c); int rt_br_recdone(Ctx *c, int cond);   /* wheels.c: versus records, one run per profile */
void rt_enter_judge(Ctx *c); u32 rt_read_judgenow(u32 a, u32 v); u32 rt_read_latenow(u32 a, u32 v); extern int rt_opt_precise; extern double rt_press_age[2]; extern u64 rt_press_vb[2];   /* rt.c: precise step timing */
void rt_enter_wheel_setup(Ctx *c); void rt_enter_wheel_update(Ctx *c);   /* wheels.c: extra song wheels */
u32 rt_read_movie(u32 a, u32 v); int rt_br_vidstart(Ctx *c, int cond);   /* wheels.c: videos for more than 19 songs */
int rt_br_sunk(Ctx *c, int cond);   /* wheels.c: slot 49 plays the pack song, not SUNKiSS DROP (the game swaps it for slot 50/51) */
u32 rt_read_unlock(u32 a, u32 v); extern int rt_opt_unlock_all;   /* rt.c: PC options "Unlock": 0 off, 1 all songs, 2 everything */
extern const FnEntry rt_fn_table[];
extern const int rt_fn_count;
extern const u32 rt_entry;

/* ---- memory: 32 MB main RAM + 16 KB scratchpad; everything else is hardware */
extern u8 *rt_ram;
extern u8 rt_spr[0x4000];
u32 rt_hw_read(u32 a, int size);
void rt_hw_write(u32 a, u64 v, int size);
u64 rt_hw_read64(u32 a);

static inline u8 *rt_ptr(u32 a) {
    /* RAM is mirrored at 0x0, 0x2 (uncached), 0x3 (uncached accelerated), 0x8, 0xA (kernel) */
    u32 hi = a >> 28;
    if (hi == 7) return (a & 0x0FFFC000u) == 0x00000000u ? rt_spr + (a & 0x3FFF) : 0;
    if (hi == 1 || hi == 5 || hi == 0xB || hi == 0xF) return 0;   /* hardware / not RAM */
    u32 p = a & 0x0FFFFFFFu;
    if (p < 0x02000000u) return rt_ram + p;
    return 0;
}
static inline u8  MR8 (u32 a) { u8 *p = rt_ptr(a); return p ? *p : (u8)rt_hw_read(a, 1); }
static inline u16 MR16(u32 a) { u8 *p = rt_ptr(a); u16 v; if (p) { memcpy(&v, p, 2); return v; } return (u16)rt_hw_read(a, 2); }
static inline u32 MR32(u32 a) { u8 *p = rt_ptr(a); u32 v; if (p) { memcpy(&v, p, 4); return v; } return rt_hw_read(a, 4); }
static inline u64 MR64(u32 a) { u8 *p = rt_ptr(a); u64 v; if (p) { memcpy(&v, p, 8); return v; } return rt_hw_read64(a); }
static inline void MW8 (u32 a, u8 v)  { u8 *p = rt_ptr(a); if (p) *p = v; else rt_hw_write(a, v, 1); }
static inline void MW16(u32 a, u16 v) { u8 *p = rt_ptr(a); if (p) memcpy(p, &v, 2); else rt_hw_write(a, v, 2); }
static inline void MW32(u32 a, u32 v) { u8 *p = rt_ptr(a); if (p) memcpy(p, &v, 4); else rt_hw_write(a, v, 4); }
static inline void MW64(u32 a, u64 v) { u8 *p = rt_ptr(a); if (p) memcpy(p, &v, 8); else rt_hw_write(a, v, 8); }

/* ---- floating point: the PS2 FPU has no inf/NaN; results clamp to +-max */
static inline float fclamp(float x) {
    if (isnan(x)) return 0.0f;
    if (x > 3.4028235e38f) return 3.4028235e38f;
    if (x < -3.4028235e38f) return -3.4028235e38f;
    return x;
}
#define SETFC(cond) do { if (cond) c->fcr31 |= (1u << 23); else c->fcr31 &= ~(1u << 23); } while (0)
float rt_fdiv(Ctx *c, float a, float b);
s32 rt_cvtw(float x);

/* ---- calls into the runtime from generated code */
void rt_call(Ctx *c, u32 addr);                 /* indirect call / jump */
void rt_fell_off(Ctx *c, u32 addr);
void rt_syscall(Ctx *c, u32 pc);
void rt_break(Ctx *c, u32 pc);
void rt_unknown(Ctx *c, u32 w, u32 pc);
void rt_div(Ctx *c, s32 a, s32 b, int pipe1);
void rt_divu(Ctx *c, u32 a, u32 b, int pipe1);
void rt_lq(Ctx *c, int rt, u32 a);  void rt_sq(Ctx *c, int rt, u32 a);
void rt_lwl(Ctx *c, int rt, u32 a); void rt_lwr(Ctx *c, int rt, u32 a);
void rt_ldl(Ctx *c, int rt, u32 a); void rt_ldr(Ctx *c, int rt, u32 a);
void rt_swl(Ctx *c, int rt, u32 a); void rt_swr(Ctx *c, int rt, u32 a);
void rt_sdl(Ctx *c, int rt, u32 a); void rt_sdr(Ctx *c, int rt, u32 a);
void rt_cop0(Ctx *c, u32 w, u32 pc);
int  rt_cpcond0(Ctx *c);
int  rt_cpcond2(Ctx *c);
void rt_lqc2(Ctx *c, int vf, u32 a); void rt_sqc2(Ctx *c, int vf, u32 a);
void rt_qmfc2(Ctx *c, int rt, int vf); void rt_qmtc2(Ctx *c, int rt, int vf);
void rt_cfc2(Ctx *c, int rt, int id);  void rt_ctc2(Ctx *c, int rt, int id);
void rt_vu0(Ctx *c, u32 w);
void rt_mmi(Ctx *c, u32 w);

/* backward-branch poll: lets timers / vblank interrupts happen inside busy loops */
extern volatile int rt_poll_count;
void rt_poll(Ctx *c);
#define RT_POLL(c) do { if (--rt_poll_count <= 0) rt_poll(c); } while (0)
/* same, remembering which game loop (its start address) was running: shown in the log's
 * [state] lines, so a stuck screen tells us what the game is waiting in */
extern u32 rt_loop_pc;
#define RT_POLLAT(c, a) do { if (--rt_poll_count <= 0) { rt_loop_pc = (a); rt_poll(c); } } while (0)

/* debug switches: getenv once per call site (getenv is slow on Windows; some checks sit on hot paths) */
/* where the time goes (log.txt every 10 s): 0 sleeping, 1 sound + IOP, 2 movie decoder,
 * 3 texture decode, 4 GPU calls, 5 showing the picture; the rest is the game's own code */
extern double rt_prof[8];
double rt_prof_now(void);
const char *rt_env(const char *name);
/* debug: DDRX_TRACE=vblank -> event lines from that VBlank on (4000 of them) */
extern int rt_trace_on;
void rt_trace(const char *fmt, ...);   /* rt.c: getenv, remembered per name */
#define RT_ENV(name) rt_env(name)
