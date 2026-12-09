/* DDR X recomp runtime - IPU (the PS2's MPEG-2 decoding chip), done in C.
 *
 * The game plays its movies (menu backgrounds, intro) with Sony's libmpeg, which feeds
 * the IPU a bitstream through DMA channel 4 (toIPU) and reads results through channel 3
 * (fromIPU) or the IPU registers. Motion compensation is done by the game itself; the IPU
 * only decodes. Commands done here:
 *   BCLR  clear the input FIFO, set the bit pointer
 *   BDEC  decode one macroblock to 16-bit samples (RAW16, 384 values)
 *   VDEC  decode one variable-length code (macroblock address increment / type / motion
 *         code / dmvector); result = value | (code length << 16)
 *   FDEC  return the next 32 bits (not consumed)
 *   SETIQ / SETVQ / SETTH  tables and thresholds
 *   CSC   colour-convert RAW8 macroblocks to RGB32 / RGB16
 *   IDEC  (intra slice decode + CSC) and PACK: logged, not done yet
 * The decoding rules (VLC tables, inverse quantisation, IDCT, scan orders) are MPEG-2's
 * (ISO/IEC 13818-2), MPEG-1 rules when CTRL.MP1 is set. Register / FIFO layout: the PS2
 * IPU as documented by PS2 emulator projects (PCSX2).
 *
 * A command runs on its own host fiber so it can stop when the bitstream runs dry and
 * carry on when the game supplies more data (DMA or FIFO writes). Anything that touches
 * the rest of the machine (finishing DMA, interrupts) is done after the fiber yields. */
#include "rt.h"
#include "plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <setjmp.h>
#include "ipu_tables.h"

extern int rt_verbose;
extern u32 rt_hwregs[];
#define REG(o) rt_hwregs[(o) >> 2]
u8 *rt_dma_ptr(u32 a, int spr);                 /* dma.c */
void rt_dma_finish(int ch);                      /* dma.c */
void rt_raise_intc_ext(int cause);               /* kernel.c */
plat_fiber *rt_cur_fiber(void);                  /* kernel.c */

/* ------------------------------------------------------------ state */
static u8  inq[16][16]; static int in_head, in_n;      /* input: internal buffer + FIFO, oldest first */
static u32 bp;                                         /* bit pointer into the oldest qword */
static u8 *outq; static u32 out_head, out_n, out_cap;  /* output qwords waiting for ch3 / FIFO reads */
static u32 ctrl;                                       /* IDP AS IVF QST MP1 PCT (as written) + CBP ECD SCD */
static u32 cmd_data, top_word; static int top_short;      /* top_short: IPU_TOP was read with fewer than 32 bits in (its BUSY bit) */
static int busy;                                       /* a command is running */
static u32 cmd_word; static int cmd_new;
static u16 iq[2][64];                                  /* 0 intra, 1 non-intra; natural order */
static u16 vqclut[16]; static u32 th0, th1;
static int dc_pred[3];
static u32 wr_acc[4]; static u32 rd_acc[4];            /* FIFO 32-bit halves */
static int ch4_active, ch4_done_pending, ch3_active;
u32 rt_ipu_stat[8];                                   /* debug counters: resumes, waits for data (ch4 on / off / done pending), commands */
static int intr_pending;
static plat_fiber *fib, *caller; static int fib_waiting;   /* waiting for input data */
static jmp_buf abort_jmp; static int abort_req;
static int log_on = -1;

#define IDP  ((ctrl >> 16) & 3)
#define AS   ((ctrl >> 20) & 1)
#define IVF  ((ctrl >> 21) & 1)
#define QST  ((ctrl >> 22) & 1)
#define MP1  ((ctrl >> 23) & 1)
#define PCT  ((ctrl >> 24) & 7)

/* ------------------------------------------------------------ fiber plumbing */
static void yield(void) { plat_fiber_switch(fib, caller); }

/* pull qwords from DMA channel 4 only as the decoder needs them (a late pull: the game may
 * still be writing the data after it starts the DMA - pulling 10 qwords ahead read the
 * first macroblock of every colour conversion before it was written). */
static u32 fill_want;
/* pull more of the compressed movie data from DMA channel 4 into the 10-quadword input queue, as long as there is room and the channel is running */
static void fill(void) {
    while (in_n < 10 && ch4_active) {
        u32 b = 0xB400;
        u32 qwc = REG(b + 0x20) & 0xFFFF;
        if (qwc == 0) {
            u32 chcr = REG(b), mod = (chcr >> 2) & 3;
            if (mod == 1) {                                   /* source chain: next tag */
                u32 tadr = REG(b + 0x30); u8 *t = rt_dma_ptr(tadr, tadr >> 31);
                static int ended; u32 tw0, tw1; if (!t) { ch4_active = 0; ch4_done_pending = 1; break; }
                memcpy(&tw0, t, 4); memcpy(&tw1, t + 4, 4);
                u32 id = (tw0 >> 28) & 7; qwc = tw0 & 0xFFFF;
                REG(b) = (chcr & 0xFFFF) | (tw0 & 0xFFFF0000);
                switch (id) {
                case 0: REG(b + 0x10) = tw1; REG(b + 0x30) = tadr + 16; ended = 1; break;         /* refe */
                case 1: REG(b + 0x10) = tadr + 16; REG(b + 0x30) = tadr + 16 + qwc * 16; ended = 0; break; /* cnt */
                case 2: REG(b + 0x10) = tadr + 16; REG(b + 0x30) = tw1; ended = 0; break;         /* next */
                case 3: case 4: REG(b + 0x10) = tw1; REG(b + 0x30) = tadr + 16; ended = 0; break; /* ref */
                default: REG(b + 0x10) = tadr + 16; REG(b + 0x30) = tadr + 16 + qwc * 16; ended = 1; break; /* end */
                }
                REG(b + 0x20) = qwc;
                if (qwc == 0) { if (ended) { ch4_active = 0; ch4_done_pending = 1; } continue; }
                (void)ended;
            } else { ch4_active = 0; ch4_done_pending = 1; break; }
        }
        u32 madr = REG(b + 0x10); u8 *p = rt_dma_ptr(madr, madr >> 31);
        int slot = (in_head + in_n) & 15;
        if (p) memcpy(inq[slot], p, 16); else memset(inq[slot], 0, 16);
        { static FILE *df; static int tried; if (!tried) { tried = 1; const char *d = RT_ENV("DDRX_IPUDUMP"); if (d) { char pth[512]; snprintf(pth, sizeof pth, "%s/in.bin", d); df = fopen(pth, "wb"); } }
          if (df) { static long tot; if (tot < (64 << 20)) { fwrite(inq[slot], 1, 16, df); tot += 16; fflush(df); } } }   /* debug: the bitstream as sent */
        in_n++;
        if (log_on) for (int k = 0; k + 8 <= 16; k++) { const u8 *q = inq[slot] + k;     /* debug: sequence headers */
            if (q[0] == 0 && q[1] == 0 && q[2] == 1 && q[3] == 0xB3) { static u32 last; u32 key = (q[4] << 24) | (q[5] << 16) | (q[6] << 8) | q[7]; if (key != last) { last = key; fprintf(stderr, "[ipu] sequence %ux%u rate code %u\n", (q[4] << 4) | (q[5] >> 4), ((q[5] & 15) << 8) | q[6], q[7] & 15); } } }
        REG(b + 0x10) = madr + 16; REG(b + 0x20) = qwc - 1;
        if (qwc - 1 == 0) {
            u32 chcr = REG(b), mod = (chcr >> 2) & 3, id = (chcr >> 28) & 7;
            if (mod != 1 || id == 0 || id == 7) { ch4_active = 0; ch4_done_pending = 1; }
        }
    }
}
/* bits waiting in the input queue / look at the next n bits (peek waits for data, peek_soft doesn't) / throw n bits away / take n bits */
static u32 avail_bits(void) { return in_n * 128 - bp; }
/* make sure n bits are there; wait for the game to send more if not */
int rt_dma_take_pending(int ch);                  /* dma.c */
static void need(u32 n) {
    for (;;) {
        fill_want = n; fill(); fill_want = 0;
        if (avail_bits() >= n) return;
        /* channel 4 started by the game but not run yet: run it now instead of waiting for
         * the next poll (that wait made the movie - and with it the whole game - run slow) */
        if (!ch4_active && rt_dma_take_pending(4)) { ch4_active = 1; continue; }
        if (abort_req) longjmp(abort_jmp, 1);
        rt_ipu_stat[ch4_done_pending ? 3 : ch4_active ? 1 : 2]++; rt_ipu_stat[5] = cmd_word; rt_ipu_stat[6] = n; rt_ipu_stat[7] = avail_bits();
        fib_waiting = 1; yield(); fib_waiting = 0;
        if (abort_req) longjmp(abort_jmp, 1);
    }
}
static inline int bit_at(u32 k) {                       /* k bits after the pointer */
    u32 pos = bp + k, q = pos >> 7, byte = (pos >> 3) & 15, bit = 7 - (pos & 7);
    return (inq[(in_head + q) & 15][byte] >> bit) & 1;
}
/* the next 32 bits from the pointer (bytes past the data read as 0) */
static inline u32 bits32(void) {
    u32 pos = bp, q = pos >> 7, byte = (pos >> 3) & 15, sh = pos & 7, have = in_n * 16 - (q * 16 + byte);
    u64 acc = 0;
    for (u32 i = 0; i < 5; i++) {
        u32 b = 0;
        if (i < have) { u32 bb = byte + i; b = inq[(in_head + q + (bb >> 4)) & 15][bb & 15]; }
        acc = (acc << 8) | b;
    }
    return (u32)(acc >> (8 - sh));
}
/* bitstream helpers: look at the next n bits (peek_soft doesn't wait for more data), skip them, or read them */
static u32 peek(int n) { need(n); return n ? bits32() >> (32 - n) : 0; }
static u32 peek_soft(int n) { return n ? bits32() >> (32 - n) : 0; }
static void skip(u32 n) {
    need(n); bp += n;
    while (bp >= 128) { bp -= 128; in_head = (in_head + 1) & 15; in_n--; }
}
static u32 getbits(int n) { u32 v = n ? peek(n) : 0; skip(n); return v; }
/* look at up to n bits without waiting for more data: *av = bits really there (the rest
 * read as 0). The real IPU decodes a code as soon as that code's own bits are in; waiting
 * for a whole table width (16-17 bits) at the end of the data stalled every last
 * macroblock until the game sent the next picture, which it only does much later on
 * 3D-dancer stages - the movie became a slide show. */
static u32 peek_try(int n, u32 *av) {
    fill();
    if (avail_bits() < (u32)n && !ch4_active && rt_dma_take_pending(4)) { ch4_active = 1; fill(); }
    *av = avail_bits();
    return bits32() >> (32 - n);
}

/* ------------------------------------------------------------ VLC decoding (lookup by prefix) */
typedef struct { u16 v; u8 len; } Lut;
typedef struct { Lut *t; int bits; } Dec;
/* build a direct lookup table for one variable-length-code table from ipu_tables.h (index = the next "maxl" bits) */
static Dec mk(const Vlc *tab) {
    int maxl = 0; for (const Vlc *e = tab; e->code; e++) { int l = (int)strlen(e->code); if (l > maxl) maxl = l; }
    Dec d = { calloc(1u << maxl, sizeof(Lut)), maxl };
    for (const Vlc *e = tab; e->code; e++) {
        int l = (int)strlen(e->code); u32 c = 0; for (int i = 0; i < l; i++) c = c * 2 + (e->code[i] - '0');
        for (u32 k = 0; k < (1u << (maxl - l)); k++) { Lut *x = &d.t[(c << (maxl - l)) | k]; x->v = (u16)e->v; x->len = l; }
    }
    return d;
}
typedef struct { u8 run, len; u16 level; } LutRL;   /* len 0 = invalid */
typedef struct { LutRL *t; int bits; } DecRL;
/* the same for the run/level tables of the DCT coefficients (16-bit index) */
static DecRL mkrl(const VlcRL *tab) {
    DecRL d = { calloc(1u << 16, sizeof(LutRL)), 16 };
    for (const VlcRL *e = tab; e->code; e++) {
        int l = (int)strlen(e->code); u32 c = 0; for (int i = 0; i < l; i++) c = c * 2 + (e->code[i] - '0');
        for (u32 k = 0; k < (1u << (16 - l)); k++) { LutRL *x = &d.t[(c << (16 - l)) | k]; x->run = e->run; x->level = e->level; x->len = l; }
    }
    return d;
}
static Dec D_MBA, D_MBT[5], D_CBP, D_MV, D_DMV, D_DCL, D_DCC;
static DecRL D_DCT[2];
static int tables_ready;
/* build all lookup tables once, on the first command */
static void init_tables(void) {
    if (tables_ready) return; tables_ready = 1;
    D_MBA = mk(T_MBA); D_MBT[1] = mk(T_MBT_I); D_MBT[2] = mk(T_MBT_P); D_MBT[3] = mk(T_MBT_B); D_MBT[4] = mk(T_MBT_D);
    D_MBT[0] = D_MBT[1];
    D_CBP = mk(T_CBP); D_MV = mk(T_MV); D_DMV = mk(T_DMV); D_DCL = mk(T_DCL); D_DCC = mk(T_DCC);
    D_DCT[0] = mkrl(T_DCT0); D_DCT[1] = mkrl(T_DCT1);
}
static int err;                                         /* bad code seen in this command */
/* decode one code; returns value, *len = bits used (0 = invalid). At the end of the
 * stream fewer bits may be there: look at what there is. */
static int vlc(const Dec *d, int *len) {
    u32 av, idx = peek_try(d->bits, &av);
    Lut x = d->t[idx];
    if (av < (u32)d->bits && !(x.len && x.len <= av)) { idx = peek(d->bits); x = d->t[idx]; }   /* not enough there yet: wait */
    if (!x.len) { err = 1; *len = 0; return 0; }
    skip(x.len); *len = x.len; return (s16)x.v;
}

/* ------------------------------------------------------------ output */
static void out_push(const void *q16) {
    if (out_n == out_cap) {
        u32 nc = out_cap ? out_cap * 2 : 1024; u8 *n = malloc((size_t)nc * 16);
        for (u32 i = 0; i < out_n; i++) memcpy(n + i * 16, outq + ((out_head + i) % out_cap) * 16, 16);
        free(outq); outq = n; out_cap = nc; out_head = 0;
    }
    memcpy(outq + ((out_head + out_n) % out_cap) * 16, q16, 16); out_n++;
}
/* take one finished quadword out of the output queue (zeros if it is empty) */
static void out_pop(u8 *q16) {
    if (!out_n) { memset(q16, 0, 16); return; }
    memcpy(q16, outq + out_head * 16, 16); out_head = (out_head + 1) % out_cap; out_n--;
}
/* outside the fiber: send what's waiting to channel 3 */
static void drain_ch3(void) {
    if (!ch3_active) return;
    u32 b = 0xB000;
    while (out_n && (REG(b + 0x20) & 0xFFFF)) {
        u32 madr = REG(b + 0x10); u8 *p = rt_dma_ptr(madr, madr >> 31);
        u8 q[16]; out_pop(q); if (p) memcpy(p, q, 16);
        REG(b + 0x10) = madr + 16; REG(b + 0x20) = (REG(b + 0x20) & 0xFFFF) - 1;
    }
    if (!(REG(b + 0x20) & 0xFFFF)) { ch3_active = 0; rt_dma_finish(3); }
}

/* ------------------------------------------------------------ scans, quantisation, IDCT */
static const u8 zigzag[64] = { 0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,
    35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63 };
static const u8 altscan[64] = { 0,8,16,24,1,9,2,10,17,25,32,40,48,56,57,49,41,33,26,18,3,11,4,12,19,27,34,42,50,58,35,43,
    51,59,20,28,5,13,6,14,21,29,36,44,52,60,37,45,53,61,22,30,7,15,23,31,38,46,54,62,39,47,55,63 };
static const u8 nonlinear_q[32] = { 0,1,2,3,4,5,6,7,8,10,12,14,16,18,20,22,24,28,32,36,40,44,48,52,56,64,72,80,88,96,104,112 };
static double costab[8][8];
/* separable 2-D IDCT in double precision, rounded (rows that are all zero are skipped:
 * most are) */
static void idct(const int *F, int *f) {
    static int ready; if (!ready) { ready = 1; for (int x = 0; x < 8; x++) for (int u = 0; u < 8; u++) costab[x][u] = (u ? 1.0 : sqrt(0.5)) * cos((2 * x + 1) * u * 3.14159265358979323846 / 16.0) / 2.0; }
    double t[64]; int rownz[8];
    for (int v = 0; v < 8; v++) {
        const int *row = F + v * 8; int nz = 0; for (int u = 0; u < 8; u++) nz |= row[u];
        rownz[v] = nz != 0;
        if (!nz) { for (int x = 0; x < 8; x++) t[v * 8 + x] = 0; continue; }
        if (!(row[1] | row[2] | row[3] | row[4] | row[5] | row[6] | row[7])) { double dc = costab[0][0] * row[0]; for (int x = 0; x < 8; x++) t[v * 8 + x] = dc; continue; }
        for (int x = 0; x < 8; x++) { double s = 0; for (int u = 0; u < 8; u++) s += costab[x][u] * row[u]; t[v * 8 + x] = s; }
    }
    for (int x = 0; x < 8; x++) for (int y = 0; y < 8; y++) {
        double s = 0; for (int v = 0; v < 8; v++) if (rownz[v]) s += costab[y][v] * t[v * 8 + x];
        f[y * 8 + x] = (int)floor(s + 0.5);
    }
}
/* the quantiser step for a 5-bit scale code: as is (MPEG-1), from the non-linear table, or doubled / clamp a coefficient to 12 bits */
static int qscale(int qsc) { return MP1 ? qsc : QST ? nonlinear_q[qsc & 31] : qsc * 2; }
/* clamp a coefficient to the 12-bit signed range MPEG allows */
static int sat(int v) { return v < -2048 ? -2048 : v > 2047 ? 2047 : v; }

/* one 8x8 block: intra (with DC) or non-intra. F = dequantised coefficients, natural order. */
static void read_block(int *F, int intra, int comp, int qs) {
    memset(F, 0, 64 * sizeof(int));
    const u8 *scan = AS ? altscan : zigzag;
    int i = 0, sum = 0;
    int tab = intra && IVF;                       /* intra_vlc_format picks table one for intra AC */
    if (intra) {
        int len, size = vlc(comp == 0 ? &D_DCL : &D_DCC, &len), diff = 0;
        if (size) { u32 b = getbits(size); diff = (b & (1u << (size - 1))) ? (int)b : (int)b - (1 << size) + 1; }
        int c = comp == 0 ? 0 : comp;             /* predictor: 0 Y, 1 Cb, 2 Cr */
        dc_pred[c] += diff;
        F[0] = MP1 ? dc_pred[c] * 8 : dc_pred[c] << (3 - IDP);
        sum = F[0]; i = 1;
    }
    int first = !intra;
    for (;;) {
        int run, level;
        u32 av, b16 = peek_try(16, &av);
        if (av < 16) {                            /* only wait if this code's bits aren't all there */
            u32 L = (first && (b16 >> 15)) ? 2 : (!tab && (b16 >> 14) == 2) ? 2 : (tab && (b16 >> 12) == 6) ? 4
                  : ((b16 >> 10) == 1) ? 6 : D_DCT[tab].t[b16].len ? D_DCT[tab].t[b16].len : 16u;
            if (L > av) b16 = peek(16);
        }
        if (first && (b16 >> 15)) {               /* non-intra first coefficient: "1s" = run 0, level 1 */
            skip(1); run = 0; level = getbits(1) ? -1 : 1;
        } else {
            if (!tab && (b16 >> 14) == 2) { skip(2); break; }           /* EOB "10" */
            if (tab && (b16 >> 12) == 6) { skip(4); break; }            /* EOB "0110" */
            if ((b16 >> 10) == 1) {                                     /* escape "000001" */
                skip(6); run = getbits(6);
                if (MP1) { int l = (s8)getbits(8); if (l == 0) l = getbits(8); else if (l == -128) l = (int)getbits(8) - 256; level = l; }
                else { int l = getbits(12); level = l & 0x800 ? l - 4096 : l; }
            } else {
                LutRL x = D_DCT[tab].t[b16];
                if (!x.len) { err = 1; return; }
                skip(x.len); run = x.run; level = getbits(1) ? -x.level : x.level;
            }
        }
        first = 0;
        i += run; if (i > 63) { err = 1; return; }
        int pos = scan[i], val;
        int W = iq[intra ? 0 : 1][pos];
        if (intra) {
            val = level * qs * W; val = MP1 ? val / 8 : val / 16;
            if (MP1 && val && !(val & 1)) val -= val > 0 ? 1 : -1;
        } else {
            int sg = level > 0 ? 1 : -1;
            val = (2 * level + sg) * W * qs; val = MP1 ? val / 16 : val / 32;
            if (MP1 && val && !(val & 1)) val -= val > 0 ? 1 : -1;
        }
        val = sat(val); F[pos] = val; sum += val;
        i++;
    }
    if (!MP1 && !(sum & 1)) F[63] ^= 1;          /* MPEG-2 mismatch control */
}

/* ------------------------------------------------------------ commands */
static void cmd_bdec(u32 c) {
    int fb = c & 0x3F, qsc = (c >> 16) & 0x1F, dt = (c >> 25) & 1, dcr = (c >> 26) & 1, mbi = (c >> 27) & 1;
    skip(fb);
    if (dcr) dc_pred[0] = dc_pred[1] = dc_pred[2] = 128 << IDP;
    int qs = qscale(qsc), cbp, len;
    if (mbi) cbp = 0x3F; else { cbp = vlc(&D_CBP, &len); if (!len) cbp = 0; }
    static s16 mb[384]; memset(mb, 0, sizeof mb);
    for (int b = 0; b < 6 && !err; b++) {
        if (!(cbp & (32 >> b))) continue;
        int F[64], f[64];
        read_block(F, mbi, b < 4 ? 0 : b - 3, qs);
        idct(F, f);
        for (int k = 0; k < 64; k++) {
            int v = f[k]; if (mbi) v = v < 0 ? 0 : v > 255 ? 255 : v; else v = v < -256 ? -256 : v > 255 ? 255 : v;
            int y = k >> 3, x = k & 7;
            if (b < 4) {
                int bx = (b & 1) * 8, row = dt ? (y * 2 + (b >> 1)) : (y + (b >> 1) * 8);
                mb[row * 16 + bx + x] = v;
            } else mb[256 + (b - 4) * 64 + k] = v;
        }
    }
    ctrl = (ctrl & ~(0x3Fu << 8)) | ((cbp & 0x3F) << 8);
    for (int q = 0; q < 48; q++) out_push((u8 *)mb + q * 16);
    { static FILE *df; static int tried, cnt; if (!tried) { tried = 1; const char *d = RT_ENV("DDRX_IPUDUMP"); if (d) { char pth[512]; snprintf(pth, sizeof pth, "%s/bdec.bin", d); df = fopen(pth, "wb"); } }
      if (df && cnt++ < 4000) { fwrite(&c, 4, 1, df); fwrite(mb, 2, 384, df); fflush(df); } }
}
/* IPU commands (bits 0-5 of each = bits to skip first). VDEC: decode one variable-length code - macroblock address increment, macroblock type, motion code or DMV - and return it with its length */
static void cmd_vdec(u32 c) {
    int fb = c & 0x3F, tbl = (c >> 26) & 3, len = 0, v = 0;
    skip(fb);
    switch (tbl) {
    case 0: v = vlc(&D_MBA, &len); break;
    case 1: v = vlc(&D_MBT[PCT <= 4 ? PCT : 1], &len); break;
    case 2: v = vlc(&D_MV, &len); if (len && v) { len++; if (getbits(1)) v = -v; } break;
    case 3: v = vlc(&D_DMV, &len); break;
    }
    cmd_data = ((u32)v & 0xFFFF) | ((u32)len << 16);
}
/* FDEC: return the next 32 bits without taking them */
static void cmd_fdec(u32 c) { skip(c & 0x3F); cmd_data = peek(32); }
/* SETIQ: load a quantiser matrix (intra or non-intra), 64 bytes */
static void cmd_setiq(u32 c) {
    skip(c & 0x3F);
    int m = (c >> 27) & 1;
    for (int k = 0; k < 64; k++) iq[m][zigzag[k]] = getbits(8);   /* bytes come in zigzag order */
}
/* SETVQ: load the 16-colour palette for vector-quantised output (not used by this game's movies) */
static void cmd_setvq(u32 c) { skip(c & 0x3F); for (int k = 0; k < 16; k++) vqclut[k] = getbits(16); }
/* CSC: colour conversion - take raw YCbCr macroblocks from the input and put RGBA32 (or RGB16) pixels in the output queue */
static void cmd_csc(u32 c) {
    { static int k; if (log_on && k++ < 2000) fprintf(stderr, "[ipu] CSC %d macroblocks\n", c & 0x7FF); }
    int mbc = c & 0x7FF, dte = (c >> 26) & 1, ofm = (c >> 27) & 1; (void)dte;
    for (int m = 0; m < mbc; m++) {
        u8 raw[384];
        for (int q = 0; q < 24; q++) { need(128 + bp); memcpy(raw + q * 16, inq[in_head], 16); in_head = (in_head + 1) & 15; in_n--; }
        { static FILE *df; static int tried, cnt; if (!tried) { tried = 1; const char *d = RT_ENV("DDRX_IPUDUMP"); if (d) { char pth[512]; snprintf(pth, sizeof pth, "%s/csc.bin", d); df = fopen(pth, "wb"); } }
          if (df && cnt++ < 3000) { fwrite(raw, 1, 384, df); fflush(df); } }
        u32 px[256];
        for (int y = 0; y < 16; y++) for (int x = 0; x < 16; x++) {
            /* same coefficients as before (1.164, 1.596, 0.391, 0.813, 2.018), in 16.16 fixed point */
            int Y = raw[y * 16 + x], Cb = raw[256 + (y / 2) * 8 + x / 2] - 128, Cr = raw[320 + (y / 2) * 8 + x / 2] - 128;
            int yy = 76284 * (Y - 16) + 32768;
            int r = (yy + 104595 * Cr) >> 16, g = (yy - 25625 * Cb - 53281 * Cr) >> 16, b = (yy + 132252 * Cb) >> 16;
            r = r < 0 ? 0 : r > 255 ? 255 : r; g = g < 0 ? 0 : g > 255 ? 255 : g; b = b < 0 ? 0 : b > 255 ? 255 : b;
            u32 a = 0x80;
            if (th0 || th1) { u32 mx = r > g ? (r > b ? r : b) : (g > b ? g : b); a = mx < th0 ? 0 : mx < th1 ? 0x40 : 0x80; }
            px[y * 16 + x] = r | (g << 8) | (b << 16) | (a << 24);
        }
        if (!ofm) for (int q = 0; q < 64; q++) out_push(&px[q * 4]);
        else {
            u16 p16[256];
            for (int i = 0; i < 256; i++) { u32 v = px[i]; p16[i] = ((v >> 3) & 31) | (((v >> 11) & 31) << 5) | (((v >> 19) & 31) << 10) | ((v >> 31) << 15); }
            for (int q = 0; q < 32; q++) out_push(&p16[q * 8]);
        }
    }
}
/* start code right after this command (byte-aligned 0x000001)? */
static void check_scd(void) {
    u32 a = (8 - (bp & 7)) & 7; u32 have = avail_bits();
    if (have >= a + 24) { u32 v = 0; for (u32 i = 0; i < 24; i++) v = (v << 1) | bit_at(a + i); if (v == 1) ctrl |= 1u << 15; }
}

/* the decoder's own fiber: waits for a command, runs it (waiting inside it whenever input runs dry or output is full), then marks the IPU idle and raises its interrupt */
static void ipu_main(int arg) {
    (void)arg;
    for (;;) {
        while (!cmd_new) yield();
        cmd_new = 0;
        if (!setjmp(abort_jmp)) {
            u32 c = cmd_word, op = c >> 28; rt_ipu_stat[4]++;
            err = 0; ctrl &= ~((1u << 14) | (1u << 15));
            static int n[16]; if (log_on && n[op]++ < 30) fprintf(stderr, "[ipu] command %X (%08X)\n", op, c);
            { extern int rt_cur_thread(void); if (op != 3 && op != 4) rt_trace("ipu cmd %X (thread %d)", op, rt_cur_thread()); }
            switch (op) {
            case 0: in_head = in_n = 0; bp = c & 0x7F; break;                    /* BCLR */
            case 1: { static int w; if (w++ < 3) fprintf(stderr, "[ipu] TODO IDEC %08X\n", c); } break;
            case 2: cmd_bdec(c); break;
            case 3: cmd_vdec(c); break;
            case 4: cmd_fdec(c); break;
            case 5: cmd_setiq(c); break;
            case 6: cmd_setvq(c); break;
            case 7: cmd_csc(c); break;
            case 8: { static int w; if (w++ < 3) fprintf(stderr, "[ipu] TODO PACK %08X\n", c); } break;
            case 9: th0 = c & 0x1FF; th1 = (c >> 16) & 0x1FF; break;            /* SETTH */
            }
            if (err) { ctrl |= 1u << 14;                                       /* ECD */
                static int e; if (e++ < 20) fprintf(stderr, "[ipu] bad data in command %08X (bit %u) - the game sees an error\n", c, bp); }   /* (chasing the video that stops on the PC) */
            if (op >= 1 && op <= 4) check_scd();
            top_word = peek_soft(32);
        }
        abort_req = 0;
        busy = 0;
        if (cmd_word >> 28) intr_pending = 1;
    }
}

/* ------------------------------------------------------------ outside interface */
static void resume(void) {
    rt_ipu_stat[0]++;
    if (!fib) { init_tables(); fib = plat_fiber_new(ipu_main, 0, 1 << 20); }
    caller = rt_cur_fiber();
    double p0 = rt_prof_now();
    plat_fiber_switch(caller, fib);
    rt_prof[2] += rt_prof_now() - p0;
    /* back on the game's side: do what the fiber left for us */
    if (ch4_done_pending) { ch4_done_pending = 0; rt_dma_finish(4); }
    drain_ch3();
    if (intr_pending) { intr_pending = 0; rt_raise_intc_ext(8); }   /* INTC 8 = IPU */
}
/* the decoder is parked waiting for data and none can have come (channel 4 off, nothing
 * queued for it, no FIFO write since): don't switch to it. The movie thread polls the IPU
 * about 2 million times a second while it waits, and each pointless switch cost time. */
static int fifo_written;
int rt_dma_is_pending(int ch);                    /* dma.c */
static void kick(void) {
    if (!(busy || cmd_new)) return;
    if (fib_waiting && !cmd_new && !ch4_active && !fifo_written && !rt_dma_is_pending(4)) return;
    fifo_written = 0;
    resume();
}
/* after the decoder ran: if it used up DMA channel 4's data, finish that channel now (outside the decoder's fiber) */
static void post(void) { if (ch4_done_pending) { ch4_done_pending = 0; rt_dma_finish(4); } }

void rt_ipu_dma(int ch) {                          /* dma.c: channel 3 or 4 started */
    if (log_on < 0) log_on = RT_ENV("DDRX_IPULOG") != 0;
    if (ch == 4) { ch4_active = 1;
        { static int k; if (log_on && k++ < 60) fprintf(stderr, "[ipu] ch4 start MADR %08X QWC %X CHCR %08X (busy %d, fifo %d)\n", REG(0xB410), REG(0xB420), REG(0xB400), busy, in_n); }
        kick(); if (!busy && ch4_active) { /* nothing waiting: just pre-fill */ } }
    else { ch3_active = 1; drain_ch3(); }
}

void rt_ipu_dma_stop(int ch) { if (ch == 4) ch4_active = 0; else ch3_active = 0; }   /* CHCR written with STR = 0 */
u32 rt_ipu_reads_by_thread[64];
void rt_ipu_line(void) {                               /* debug: IPU and its DMA channels, for the log */
    extern u32 rt_dma_dstat(void);
    fprintf(stderr, "[state] ipu busy %d cmd %08X waiting %d fifo %d out %u | ch3 %08X qwc %X | ch4 %08X qwc %X on %d | D_STAT %08X\n",
            busy, cmd_word, fib_waiting, in_n, out_n, REG(0xB000), REG(0xB020), REG(0xB400), REG(0xB420), ch4_active, rt_dma_dstat());
}
/* hw.c: a read of an IPU register (32 bits at a time) - 0x2000 command result, 0x2004 its busy bit, 0x2010 control / status with the queue fill levels, 0x2020 bit position, 0x2030 the next 32 bits of the stream (0x2034 busy), 0x7000-0x700C the output queue */
u32 rt_ipu_read(u32 o) {
    { extern int rt_cur_thread(void); rt_ipu_reads_by_thread[rt_cur_thread() & 63]++; }
    if (log_on < 0) log_on = RT_ENV("DDRX_IPULOG") != 0;
    if (busy) kick();
    switch (o) {
    case 0x2000: return cmd_data;
    case 0x2004: return busy ? 0x80000000u : 0;
    case 0x2010: { if (!busy) { fill(); post(); } u32 ifc = in_n > 2 ? in_n - 2 : 0, ofc = out_n > 8 ? 8 : out_n;
                   return (ctrl & ~0x800000FFu) | (ifc & 15) | ((ofc & 15) << 4) | (busy ? 0x80000000u : 0); }
    case 0x2020: { if (!busy) { fill(); post(); } u32 fp = in_n > 2 ? 2 : in_n, ifc = in_n - fp; return (bp & 0x7F) | ((ifc & 15) << 8) | (fp << 16); }
    /* IPU_TOP: the next 32 bits, and (upper word, bit 31) BUSY while fewer than 32 bits of
     * data are in. BUSY used to mean only "a command is running", so at the very end of a
     * DMA chunk the game took the zeros past the data as real bits: "00 00 01" + padding
     * read as a picture start code (0x00000100), the movie library lost its place, scanned
     * on and decided the video had ended - "Always on My Mind" stopped 28 s in, every time
     * (measured on Linux; same signs in the PC log: movie thread gone, IPU idle, ch4 left
     * with QWC 1FF2). Started-but-not-run channel 4 data is taken first, as the real DMA
     * would already have filled the FIFO. */
    case 0x2030:
        if (!busy) {
            fill();
            if (avail_bits() < 32 && !ch4_active && rt_dma_take_pending(4)) { ch4_active = 1; fill(); }
            top_word = peek_soft(32); top_short = avail_bits() < 32; post();
        }
        return top_word;
    case 0x2034: return busy || top_short ? 0x80000000u : 0;
    case 0x7000: case 0x7004: case 0x7008: case 0x700C: {
        if (o == 0x7000) { u8 q[16]; out_pop(q); memcpy(rd_acc, q, 16); }
        return rd_acc[(o >> 2) & 3]; }
    }
    return 0;
}
/* hw.c: a write to an IPU register - 0x2000 starts a command, 0x2010 control (reset, picture type, flags) */
void rt_ipu_write(u32 o, u64 v, int size) {
    if (log_on < 0) log_on = RT_ENV("DDRX_IPULOG") != 0;
    if (o == 0x2000) {                             /* IPU_CMD */
        if (busy) { static int w; if (w++ < 5) fprintf(stderr, "[ipu] command %08X while busy\n", (u32)v); return; }
        cmd_word = (u32)v; cmd_new = 1; busy = 1; resume(); return;
    }
    if (o == 0x2010) {                             /* IPU_CTRL */
        u32 x = (u32)v;
        { static int k; if (log_on && k++ < 20) fprintf(stderr, "[ipu] CTRL = %08X (size %d)\n", x, size); }
        if (x & 0x40000000u) {                     /* RST */
            if (busy) { static int r; if (r++ < 20) fprintf(stderr, "[ipu] reset by the game while busy (command %08X)\n", cmd_word); abort_req = 1; resume(); }
            busy = 0; cmd_new = 0; in_head = in_n = 0; bp = 0; out_head = out_n = 0; cmd_data = 0;
        }
        ctrl = (ctrl & 0x0000FF00u) | (x & 0x07F30000u);
        return;
    }
    if (o >= 0x7010 && o < 0x7020) {               /* input FIFO */
        if (size == 8) { wr_acc[(o & 8) >> 2] = (u32)v; wr_acc[((o & 8) >> 2) + 1] = (u32)(v >> 32); }
        else wr_acc[(o >> 2) & 3] = (u32)v;
        if ((size == 8 && (o & 8)) || (size == 4 && (o & 0xC) == 0xC)) {
            { static int k; if (log_on && k++ < 20) fprintf(stderr, "[ipu] FIFO write (fifo %d, busy %d)\n", in_n, busy); }
            if (in_n < 16) { memcpy(inq[(in_head + in_n) & 15], wr_acc, 16); in_n++; }
            fifo_written = 1;
            if (busy) kick();
        }
    }
}
