/* DDR X recomp runtime - EE DMA controller and VIF1.
 *
 * Channels used by the game: 1 VIF1 (VU1 data/code + GS data), 2 GIF (GS data),
 * 8 fromSPR (0x1000D000, scratchpad -> RAM) / 9 toSPR (0x1000D400, RAM -> scratchpad),
 * 5/6 SIF (handled in iop.c via syscalls).
 * Stall control (D_CTRL STS bits 4-5, STD bits 6-7, D_STADR 0x1000E030): DDR X builds
 * its display lists in scratchpad, fromSPR copies them to a ring in RAM, and VIF1 runs a
 * never-ending chain of 'refs' tags that stalls when it reaches D_STADR (what fromSPR
 * has written so far). So VIF1 stays running and resumes after each fromSPR copy.
 * MFIFO (D_CTRL MFD bits 2-3 = 2 VIF1 / 3 GIF, ring D_RBSR (size mask) 0x1000E040 / D_RBOR (base) 0x1000E050):
 * DDR X actually uses this: fromSPR writes into a ring in RAM (0xB00000, 256 KB) and VIF1
 * follows the tags in that ring, waiting whenever it catches up with fromSPR's MADR.
 * Register map per channel: CHCR +0, MADR +0x10, QWC +0x20, TADR +0x30, ASR0 +0x40,
 * ASR1 +0x50, SADR +0x80. CHCR: DIR 0, MOD 2-3 (0 normal, 1 chain), ASP 4-5, TTE 6,
 * TIE 7, STR 8, TAG 16-31.  Source-chain tag: QWC 0-15, ID 28-30, IRQ 31, ADDR 32-62,
 * SPR 63; ID 0 refe 1 cnt 2 next 3 ref 4 refs 5 call 6 ret 7 end.
 *
 * A started transfer stays "running" (STR=1) until the game looks at it twice or the
 * next interrupt point, so code that checks "is it running?" right after starting
 * sees what real hardware would show. */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>

extern int rt_verbose;
extern u32 rt_hwregs[0x4000];
#define REG(o) rt_hwregs[(o) >> 2]
void rt_gif_qwords(const u32 *q, u32 nq, int path);     /* gs.c */
void rt_vu1_run(u32 pc);                                 /* vu1.c */
extern u8 rt_vu1_mem[0x4000], rt_vu1_code[0x4000];
extern u32 rt_vu1_code_dirty;                           /* vu1.c: rescan the code before the next run */
extern u32 rt_vu1_vi[16];
void rt_raise_dmac(int ch);                              /* kernel.c */

static const u32 chbase[10] = { 0x8000, 0x9000, 0xA000, 0xB000, 0xB400, 0xC000, 0xC400, 0xC800, 0xD000, 0xD400 };
/* DMA channel number (0-9) for a register offset, -1 if it isn't a channel register */
static int ch_of(u32 o) { for (int i = 0; i < 10; i++) if (chbase[i] == (o & 0xFF00)) return i; return -1; }
static u32 dstat;                 /* D_STAT: bits 0-9 channel done, 16-25 mask */
static u32 pending[10], kick_seq; static int reads[10];   /* pending[ch] = start order (0 = not pending) */

u32 rt_dma_dstat(void) { return dstat; }
/* EnableDmac / DisableDmac (kernel.c) set the channel's D_STAT mask bit like the real
 * kernel does. Without it, channel 3 never interrupted: the 3D-dancer stages convert their
 * pictures in 1023-macroblock chunks and start each next chunk from the ch3 interrupt, so
 * the game waited forever (Linux) or crawled (Windows). */
void rt_dma_set_mask(int ch, int on) { if (on) dstat |= 1u << (16 + ch); else dstat &= ~(1u << (16 + ch)); }
/* write to D_STAT: a 1 clears that channel's "finished" flag (low bits) and flips its interrupt-enable bit (high bits) */
void rt_dma_dstat_write(u32 v) { dstat = (dstat & ~(v & 0x3FF)) ^ (v & 0x3FF0000); }

/* ------------------------------------------------------------ memory for DMA */
static u8 *dmaptr(u32 a, int spr) {
    if (spr) return rt_spr + (a & 0x3FF0);
    return rt_ptr(a & 0x7FFFFFF0) ? rt_ptr(a & 0x7FFFFFF0) : rt_ptr((a & 0x01FFFFF0));
}

/* ------------------------------------------------------------ VIF1 */
typedef struct {
    u32 cycle_cl, cycle_wl, mode, mask, row[4], col[4], ofst, base, tops, top, itop, itops, mark;
    u32 dbf;
    /* in-progress command */
    u32 cmd, num, imm, left, addr, wcount, cyc;
    u32 buf[4]; int nbuf;
} Vif;
static Vif vif1;

static void vif_unpack_write(Vif *v, u32 code, const u32 *data, u32 *consumed, u32 avail_words);

/* run VU1 at an address, as MSCAL/MSCNT do; swaps the TOPS double buffer */
static void vu1_call(Vif *v, u32 pc) {
    /* VU1's registers keep their values between calls, as on the PS2: the game's setup routine
     * sets VI14 = 1024 once and later routines read it. (We used to zero VI14 on every call.) */
    extern u32 rt_vu1_top, rt_vu1_itop;
    rt_vu1_top = v->tops; rt_vu1_itop = v->itops;
    v->top = v->tops;
    if (v->dbf) { v->tops = v->base; v->dbf = 0; } else { v->tops = v->base + v->ofst; v->dbf = 1; }
    v->itop = v->itops;
    rt_vu1_run(pc);
}

/* feed 32-bit words to VIF1; returns when all words are taken */
static void vif1_words(const u32 *w, u32 n) {
    Vif *v = &vif1;
    u32 i = 0;
    while (i < n) {
        if (v->left == 0) {                       /* new VIF code */
            u32 code = w[i++];
            u32 cmd = (code >> 24) & 0x7F, num = (code >> 16) & 0xFF, imm = code & 0xFFFF;
            v->cmd = cmd; v->num = num; v->imm = imm;
            switch (cmd) {
            case 0x00: break;                                             /* NOP */
            case 0x01: v->cycle_cl = imm & 0xFF; v->cycle_wl = imm >> 8; break;   /* STCYCL */
            case 0x02: v->ofst = imm & 0x3FF; v->dbf = 0; v->tops = v->base; break; /* OFFSET */
            case 0x03: v->base = imm & 0x3FF; break;                       /* BASE */
            case 0x04: v->itops = imm & 0x3FF; break;                      /* ITOP */
            case 0x05: v->mode = imm & 3; break;                           /* STMOD */
            case 0x06: { static int k; if (RT_ENV("DDRX_MSKLOG") && k++ < 200) fprintf(stderr, "[vif1] MSKPATH3 %X\n", imm); } break;   /* MSKPATH3 */
            case 0x07: v->mark = imm; break;                               /* MARK */
            case 0x10: case 0x11: case 0x13: break;                        /* FLUSHE/FLUSH/FLUSHA */
            case 0x14: case 0x15: vu1_call(v, imm * 8); break;             /* MSCAL / MSCALF */
            case 0x17: { extern u32 rt_vu1_pc; vu1_call(v, rt_vu1_pc); break; }   /* MSCNT */
            case 0x20: v->left = 1; break;                                 /* STMASK */
            case 0x30: case 0x31: v->left = 4; v->nbuf = 0; break;         /* STROW / STCOL */
            case 0x4A: v->left = (num ? num : 256) * 2; v->addr = imm * 8;  /* MPG */
                { extern void rt_vu1_mpg(u32 pair, u32 npairs); rt_vu1_mpg(imm & 0x7FF, num ? num : 256); }   /* vu1.c: module bookkeeping */
                break;
            case 0x50: case 0x51: v->left = (imm ? imm : 65536) * 4; v->nbuf = 0; break; /* DIRECT/HL */
            default:
                if (cmd >= 0x60) {                                          /* UNPACK */
                    u32 vn = (cmd >> 2) & 3, vl = cmd & 3, nn = num ? num : 256;
                    u32 bits = (vl == 0 ? 32 : vl == 1 ? 16 : vl == 2 ? 8 : 16) * (vl == 3 ? 1 : (vn + 1));
                    u32 nwrite = nn, nread;
                    /* with CL < WL ("filling") fewer vectors come from memory */
                    if (v->cycle_wl > v->cycle_cl && v->cycle_cl) nread = (nwrite / v->cycle_wl) * v->cycle_cl + (nwrite % v->cycle_wl < v->cycle_cl ? nwrite % v->cycle_wl : v->cycle_cl);
                    else nread = nwrite;
                    v->left = (nread * bits + 31) / 32;
                    v->addr = (imm & 0x3FF) + ((imm & 0x8000) ? v->tops : 0);
                    v->wcount = 0; v->cyc = 0; v->nbuf = 0;
                    if (v->left == 0) break;
                } else {
                    static int n; if (n++ < 20) fprintf(stderr, "[vif1] TODO code %08X\n", code);
                }
            }
            continue;
        }
        /* data for the current command */
        u32 cmd = v->cmd;
        if (cmd == 0x20) { v->mask = w[i++]; v->left = 0; continue; }
        if (cmd == 0x30 || cmd == 0x31) {
            (cmd == 0x30 ? v->row : v->col)[v->nbuf++] = w[i++]; v->left--; continue;
        }
        if (cmd == 0x4A) {
            u32 k = n - i < v->left ? n - i : v->left;
            for (u32 j = 0; j < k; j++) {
                u32 off = (v->addr + ((v->num ? v->num : 256) * 2 - v->left) * 4) & 0x3FFF;   /* addr is a byte offset */
                memcpy(rt_vu1_code + off, &w[i + j], 4); v->left--; rt_vu1_code_dirty = 1;
            }
            i += k; continue;
        }
        if (cmd == 0x50 || cmd == 0x51) {
            /* collect whole qwords and pass them to the GIF (PATH2) */
            while (i < n && v->left) {
                v->buf[v->nbuf++] = w[i++]; v->left--;
                if (v->nbuf == 4) { rt_gif_qwords(v->buf, 1, 2); v->nbuf = 0; }
            }
            continue;
        }
        if (cmd >= 0x60) {
            u32 used = 0;
            vif_unpack_write(v, cmd, w + i, &used, n - i);
            i += used; continue;
        }
        i++; v->left--;   /* unknown data: skip */
    }
}

/* UNPACK: expand packed data into VU1 data memory (128-bit vectors) */
static void vif_unpack_write(Vif *v, u32 cmd, const u32 *data, u32 *consumed, u32 avail) {
    u32 vn = (cmd >> 2) & 3, vl = cmd & 3, msk = (cmd >> 4) & 1, usn = (v->imm >> 14) & 1;
    u32 comps = vl == 3 ? 1 : vn + 1;
    u32 esize = vl == 0 ? 4 : vl == 1 ? 2 : vl == 2 ? 1 : 2;
    /* gather bytes of this command; v->left counts remaining 32-bit words */
    static u8 acc[4096 * 16]; static u32 accn;
    if (v->wcount == 0 && v->nbuf == 0) accn = 0;
    u32 k = avail < v->left ? avail : v->left;
    memcpy(acc + accn, data, k * 4); accn += k * 4; v->left -= k; *consumed = k;
    v->nbuf = 1;
    if (v->left) return;
    /* all data present: write the vectors */
    u32 nn = v->num ? v->num : 256;
    u32 cl = v->cycle_cl ? v->cycle_cl : 1, wl = v->cycle_wl ? v->cycle_wl : 1;
    u32 addr = v->addr, src = 0;
    for (u32 n = 0; n < nn; n++) {
        u32 cycpos = n % wl;                                   /* position in the write cycle (WL vectors) */
        u32 out[4];
        int from_mem = !(wl > cl && cycpos >= cl);
        if (from_mem) {
            if (vl == 3) {                                    /* V4-5: RGBA 5:5:5:1 */
                u16 c; memcpy(&c, acc + src, 2); src += 2;
                out[0] = (c & 31) << 3; out[1] = ((c >> 5) & 31) << 3; out[2] = ((c >> 10) & 31) << 3; out[3] = (c >> 15) << 7;
            } else {
                for (u32 j = 0; j < comps; j++) {
                    u32 x;
                    if (esize == 4) memcpy(&x, acc + src, 4);
                    else if (esize == 2) { u16 h; memcpy(&h, acc + src, 2); x = usn ? h : (u32)(s32)(s16)h; }
                    else { u8 b = acc[src]; x = usn ? b : (u32)(s32)(s8)b; }
                    src += esize; out[j] = x;
                }
                if (vn == 0) { out[1] = out[2] = out[3] = out[0]; }       /* S: broadcast */
                else if (vn == 1) { out[2] = out[0]; out[3] = out[1]; }    /* V2: z,w undefined-ish */
                else if (vn == 2) { out[3] = 0; }
            }
        }
        u32 *dst = (u32 *)(rt_vu1_mem + ((addr & 0x3FF) * 16));
        for (int j = 0; j < 4; j++) {
            u32 m = msk ? (v->mask >> ((cycpos > 3 ? 3 : cycpos) * 8 + j * 2)) & 3 : 0;
            u32 val = from_mem ? out[j] : 0;
            if (!from_mem && !msk) m = 0;    /* filling write without mask: game supplies via mask normally */
            if (m == 1) val = v->row[j];
            else if (m == 2) val = v->col[cycpos > 3 ? 3 : cycpos];
            else if (m == 3) continue;       /* write protect */
            else if (v->mode == 1) val += v->row[j];             /* offset mode */
            else if (v->mode == 2) { val += v->row[j]; v->row[j] = val; }   /* difference mode */
            if (vn == 2 && j == 3 && from_mem && !msk) { continue; }   /* V3: w untouched */
            dst[j] = val;
        }
        /* advance address: skipping when CL > WL */
        addr += 1; if (cl > wl && cycpos == wl - 1) addr += cl - wl;
    }
    v->nbuf = 0; v->wcount = 0;
}

/* ------------------------------------------------------------ channel transfers */
static void send(int ch, u32 addr, u32 qwc, int spr) {
    if (ch == 2) {                                         /* GIF: hand over runs of contiguous memory at once */
        u32 q = 0;
        while (q < qwc) {
            u8 *p = dmaptr(addr + q * 16, spr);
            if (!p) { fprintf(stderr, "[dma] ch%d bad address %08X\n", ch, addr + q * 16); return; }
            u32 run = 1;
            while (q + run < qwc && run < 4096 && dmaptr(addr + (q + run) * 16, spr) == p + run * 16) run++;
            rt_gif_qwords((const u32 *)p, run, 3);
            q += run;
        }
        return;
    }
    for (u32 q = 0; q < qwc; q++) {
        u8 *p = dmaptr(addr + q * 16, spr);
        if (!p) { fprintf(stderr, "[dma] ch%d bad address %08X\n", ch, addr + q * 16); return; }
        u32 w[4]; memcpy(w, p, 16);
        if (ch == 1) vif1_words(w, 4);
        else if (ch == 2) rt_gif_qwords(w, 1, 3);
        else if (ch == 9) { u32 sadr = REG(chbase[9] + 0x80); memcpy(rt_spr + ((sadr + q * 16) & 0x3FF0), w, 16); }
    }
}

static int stalled[10];
/* a channel's transfer is done: clear its busy bit, set its flag in D_STAT, and remember to raise its interrupt */
static void finish(int ch, u32 chcr) {
    u32 b = chbase[ch];
    if (ch != 8 && ch != 2) rt_trace("dma %d done", ch);
    REG(b) = chcr & ~0x100u; stalled[ch] = 0;
    dstat |= 1u << ch;
    if (dstat & (1u << (16 + ch))) rt_raise_dmac(ch);
}
static void run_channel(int ch);
/* stall control (D_CTRL): when the channel named as the stall source has moved data up to "madr", record it in D_STADR so a drain channel waiting on it can go on */
static void stall_source_done(int ch, u32 madr) {
    u32 dctrl = REG(0xE000), sts = (dctrl >> 4) & 3, std = (dctrl >> 6) & 3;
    int src = sts == 1 ? 5 : sts == 2 ? 8 : sts == 3 ? 3 : -1;
    if (src != ch) return;
    REG(0xE030) = madr;                                    /* D_STADR */
    int dst = std == 1 ? 1 : std == 2 ? 2 : std == 3 ? 7 : -1;
    if (dst >= 0 && stalled[dst]) run_channel(dst);        /* let the stalled chain go on */
}

static inline u32 ring(u32 a) { return REG(0xE050) + (a & REG(0xE040)); }   /* D_RBOR base + (a & D_RBSR) */
static void send_ring(int ch, u32 addr, u32 qwc) { for (u32 q = 0; q < qwc; q++) send(ch, ring(addr + q * 16), 1, 0); }

/* for ipu.c / gs.c: host pointer for a DMA address (spr = in the scratchpad), finish a channel now, and "has this channel's interrupt been asked for" (cleared by asking) */
u8 *rt_dma_ptr(u32 a, int spr) { return dmaptr(a, spr); }
/* finish channel ch right now (kernel.c uses this when the game waits on a transfer) */
void rt_dma_finish(int ch) { finish(ch, REG(chbase[ch])); }
void rt_ipu_dma(int ch);                             /* ipu.c */
static void run_channel(int ch) {
    if (ch == 3 || ch == 4) { rt_ipu_dma(ch); return; }   /* fromIPU / toIPU: the IPU moves the data */
    u32 b = chbase[ch];
    u32 chcr = REG(b), mod = (chcr >> 2) & 3, tte = (chcr >> 6) & 1;
    if (!(chcr & 0x100)) return;
    if (ch == 8) {                                   /* fromSPR: SPR (SADR) -> RAM (MADR) */
        u32 qwc = REG(b + 0x20), madr = REG(b + 0x10), sadr = REG(b + 0x80);
        int mfd = (REG(0xE000) >> 2) & 3;
        for (u32 q = 0; q < qwc; q++) {
            u32 a = mfd >= 2 ? ring(madr + q * 16) : madr + q * 16;
            u8 *d = dmaptr(a, 0); if (d) memcpy(d, rt_spr + ((sadr + q * 16) & 0x3FF0), 16);
        }
        madr = mfd >= 2 ? ring(madr + qwc * 16) : madr + qwc * 16;
        REG(b + 0x10) = madr; REG(b + 0x80) = sadr + qwc * 16; REG(b + 0x20) = 0;
        finish(ch, chcr);
        stall_source_done(8, madr);
        if (mfd >= 2) { int dr = mfd == 2 ? 1 : 2; if (stalled[dr]) run_channel(dr); }   /* MFIFO: wake the drain */
        return;
    }
    if (mod == 0) {                                  /* normal */
        u32 qwc = REG(b + 0x20), madr = REG(b + 0x10);
        send(ch, madr, qwc, madr >> 31);
        if (ch == 9) REG(b + 0x80) += qwc * 16;
        REG(b + 0x10) = madr + qwc * 16; REG(b + 0x20) = 0;
        finish(ch, chcr);
        return;
    }
    /* source chain */
    u32 dctrl = REG(0xE000), std = (dctrl >> 6) & 3;
    int stall_me = (std == 1 && ch == 1) || (std == 2 && ch == 2);
    int mfd = (dctrl >> 2) & 3, mfifo = (mfd == 2 && ch == 1) || (mfd == 3 && ch == 2);
    u32 tadr = REG(b + 0x30), qwc = REG(b + 0x20), madr = REG(b + 0x10);
    u32 asr[2] = { REG(b + 0x40), REG(b + 0x50) }; int asp = (chcr >> 4) & 3;
    if (qwc) { send(ch, madr, qwc, madr >> 31); REG(b + 0x20) = 0; }
    int end = 0;
    for (int guard = 0; guard < 1000000 && !end; guard++) {
        if (mfifo) {
            tadr = ring(tadr);
            if (tadr == REG(chbase[8] + 0x10)) {                /* ring empty: wait for fromSPR */
                REG(b + 0x30) = tadr; stalled[ch] = 1; REG(b) = chcr | 0x100; return;
            }
        }
        u8 *t = dmaptr(tadr, tadr >> 31);
        if (!t) { fprintf(stderr, "[dma] ch%d bad tag address %08X\n", ch, tadr); end = 1; break; }
        u32 tw[4]; memcpy(tw, t, 16);
        u32 id = (tw[0] >> 28) & 7, irq = tw[0] >> 31; qwc = tw[0] & 0xFFFF;
        u32 addr = tw[1] & 0x7FFFFFF0; int spr = tw[1] >> 31;
        if (id == 4 && stall_me && addr + qwc * 16 > REG(0xE030)) {      /* refs past what's been written: wait */
            REG(b + 0x30) = tadr; stalled[ch] = 1;
            REG(b + 0x40) = asr[0]; REG(b + 0x50) = asr[1]; REG(b) = (chcr & ~0x30u) | (asp << 4);
            return;
        }
        chcr = (chcr & 0xFFFF) | (tw[0] & 0xFFFF0000);
        if (tte && ch == 1) vif1_words(tw + 2, 2);     /* tag's upper 64 bits go to VIF */
        switch (id) {
        case 0: send(ch, addr, qwc, spr); end = 1; tadr += 16; break;                 /* refe */
        case 1: if (mfifo) send_ring(ch, tadr + 16, qwc); else send(ch, tadr + 16, qwc, tadr >> 31);
                tadr = tadr + 16 + qwc * 16; break;                                    /* cnt */
        case 2: if (mfifo) send_ring(ch, tadr + 16, qwc); else send(ch, tadr + 16, qwc, tadr >> 31);
                tadr = addr; break;                                                    /* next */
        case 3: case 4: send(ch, addr, qwc, spr); tadr += 16; break;                 /* ref/refs */
        case 5: send(ch, tadr + 16, qwc, tadr >> 31);                                 /* call */
                if (asp < 2) asr[asp++] = tadr + 16 + qwc * 16; tadr = addr; break;
        case 6: send(ch, tadr + 16, qwc, tadr >> 31);                                 /* ret */
                if (asp > 0) tadr = asr[--asp]; else end = 1; break;
        case 7: send(ch, tadr + 16, qwc, tadr >> 31); end = 1; break;                 /* end */
        }
        REG(b + 0x30) = tadr;
        if (irq && (chcr & 0x80)) end = 1;
    }
    REG(b + 0x30) = tadr; REG(b + 0x20) = 0;
    REG(b + 0x40) = asr[0]; REG(b + 0x50) = asr[1];
    finish(ch, chcr);
}

/* Started channels run in the order the game started them (was: by channel number,
 * which ran a texture upload on ch2 before draw lists kicked earlier through ch8 -> VIF1,
 * so the draws read the next texture: broken lines/dots on the title screen). */
static void run_pending_upto(u32 seq) {
    for (;;) {
        int best = -1;
        for (int c = 0; c < 10; c++) if (pending[c] && pending[c] <= seq && (best < 0 || pending[c] < pending[best])) best = c;
        if (best < 0) return;
        pending[best] = 0; run_channel(best);
    }
}
u32 rt_dma_kicks[10];                                  /* per channel, for the speed report */
void rt_dma_start(int o) {
    int ch = ch_of(o); if (ch < 0) return;
    rt_dma_kicks[ch]++; if (ch != 3 && ch != 8 && ch != 2) rt_trace("dma %d start qwc %X", ch, REG(o + 0x20));
    static int n[10];
    if (n[ch]++ < 2 && rt_verbose)
        fprintf(stderr, "[dma] channel %d start: CHCR %08X MADR %08X QWC %X TADR %08X\n", ch, REG(o), REG(o + 0x10), REG(o + 0x20), REG(o + 0x30));
    if (ch == 5 || ch == 6) { REG(o) &= ~0x100u; return; }   /* SIF: done by iop.c */
    if (pending[ch]) run_pending_upto(pending[ch]);       /* restarted: finish the old one first */
    pending[ch] = ++kick_seq; reads[ch] = 0;
    rt_poll_count = 1;
}
/* the IPU ran out of data: if the game has started DMA channel 4 but it hasn't been run
 * yet (channels start lazily), take it now. Returns 1 if it was waiting. */
int rt_dma_is_pending(int ch) { return pending[ch] != 0; }
/* did channel ch start a transfer we haven't run yet? Clears the flag when it says yes. */
int rt_dma_take_pending(int ch) { if (!pending[ch]) return 0; pending[ch] = 0; return 1; }
void rt_ipu_dma_stop(int ch);                         /* ipu.c */
void rt_dma_stop(int o) { int ch = ch_of(o); if (ch < 0) return; pending[ch] = 0; if (ch == 3 || ch == 4) rt_ipu_dma_stop(ch); }
/* CHCR read: the first look after a start still shows "running" */
u32 rt_dma_chcr_read(u32 o, u32 v) {
    int ch = ch_of(o);
    if (ch >= 0 && stalled[ch]) return v | 0x100;          /* waiting on stall control: still running */
    if (ch >= 0 && pending[ch]) {
        if (reads[ch]++ < 1) return v | 0x100;
        run_pending_upto(pending[ch]);                     /* this one, and anything kicked before it */
        return REG(o);
    }
    return v;
}
/* interrupt points: finish everything that was started */
void rt_dma_poll(void) { run_pending_upto(0xFFFFFFFFu); }
