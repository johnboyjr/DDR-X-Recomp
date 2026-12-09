/* DDR X recomp runtime - IOP CPU interpreter, for the game's sound driver.
 *
 * The game's sound driver (SOUND\SDDRVIOP.IRX, "KCES SoundDriver") is IOP code. It is
 * read from the player's own disc at run time and run here in a small MIPS R3000
 * interpreter, the same way the disc's art is loaded at run time. Nothing of it is
 * shipped with these tools.
 *
 * What is here:
 *   - IRX loader: copies .text/.rodata/.data, clears .bss, applies the relocations
 *     (R_MIPS_32/26/HI16/LO16), and finds the import stubs (the 0x41E00000 tables).
 *   - The interpreter (MIPS I, delay slots; the load delay is not modelled - the
 *     driver's compiler put nops there).
 *   - The IOP kernel calls the driver imports, done in C ("HLE"): threads, sleep /
 *     wakeup, DelayThread, alarms, interrupts on/off, memory, SIF RPC server side,
 *     SIF DMA to the EE. The libsd calls go to spu2.c.
 *
 * Import numbers -> names: Sony's standard export tables (sysmem, thbase, sifcmd, ...).
 * The libsd numbers were matched by how the driver calls them (labelled in spu2.c).
 * IOP time: advanced by the sound mixer, 768 IOP clocks (36.864 MHz) per 48 kHz sample.
 */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>

extern int rt_verbose;
extern u8 *rt_iop_ram;                          /* iop.c: the 2 MB of IOP memory */
#define RAM rt_iop_ram
/* IOP memory access for the interpreter: 32 / 16 / 8-bit reads and writes (addresses wrap inside the 2 MB, aligned down) */
static inline u32 R32(u32 a) { u32 v; memcpy(&v, RAM + (a & 0x1FFFFC), 4); return v; }
/* IOP memory reads/writes, 2 MB wrapped */
static inline u16 R16(u32 a) { u16 v; memcpy(&v, RAM + (a & 0x1FFFFE), 2); return v; }
static inline u8  R8(u32 a)  { return RAM[a & 0x1FFFFF]; }
static inline void W32(u32 a, u32 v) { memcpy(RAM + (a & 0x1FFFFC), &v, 4); }
static inline void W16(u32 a, u16 v) { memcpy(RAM + (a & 0x1FFFFE), &v, 2); }
static inline void W8(u32 a, u8 v)   { RAM[a & 0x1FFFFF] = v; }

/* libsd (spu2.c) */
u32  rt_spu2_libsd(int fn, u32 *a, u32 (*arg)(int));
/* EE side (iop.c) */
void rt_iop_rpc_done(int req, u32 retptr);

/* ------------------------------------------------------------ memory map we use */
#define IRX_BASE   0x010000u                    /* where the driver is loaded */
#define HEAP_LO    0x020000u                    /* AllocSysMemory: 0x020000..0x0F0000 */
#define HEAP_HI    0x0F0000u                    /* (iop.c keeps 0x100000.. for its buffers) */
#define MAGIC      0x1FFF00u                    /* return addresses we catch (never code) */
#define RET_INTR   (MAGIC + 0x00)
#define RET_RPC    (MAGIC + 0x10)
#define RET_THREAD (MAGIC + 0x20)

/* ------------------------------------------------------------ CPU state */
typedef struct { u32 r[32], hi, lo, pc, npc; } Cpu;
static Cpu cpu;

/* import stubs: address -> library + function number */
typedef struct { u32 addr; char lib[9]; int fn; } Stub;
static Stub stubs[128]; static int nstubs;
static u32 stub_lo = 0xFFFFFFFF, stub_hi;

/* ------------------------------------------------------------ threads */
enum { TH_FREE, TH_DORMANT, TH_READY, TH_SLEEP, TH_DELAY, TH_RPC };
typedef struct {
    int state, prio, wakeups;
    Cpu ctx;
    u32 entry, stack, stacksize, gp;
    unsigned long long delay_until;
    int rpc_q;                                   /* RpcLoop: which queue it serves */
    int rpc_req;                                 /* request being served (-1 none) */
} Thread;
#define NTH 16
static Thread th[NTH];
static int cur = -1;                             /* running thread, -1 = none */
static int need_resched;
static unsigned long long iop_clock;             /* 36.864 MHz */
static int in_intr;

/* alarms */
typedef struct { int used; unsigned long long due; u32 handler, arg; } Alarm;
static Alarm alarms[16];

/* SIF RPC (IOP side) */
typedef struct { int used; u32 sid, func, buff, qd; } RServ;
static RServ rserv[8];
typedef struct { int used; int server; u32 fno, size; int ee_req; } RReq;
static RReq rreq[64]; static int rq_head, rq_tail;

static u32 heap_top = HEAP_LO;
static int loaded;

/* ------------------------------------------------------------ IRX loader */
static u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
/* a 16-bit number from a file's bytes */
static u16 rd16(const u8 *p) { u16 v; memcpy(&v, p, 2); return v; }

/* load an IOP module (.IRX, a relocatable ELF) from the disc's bytes at "base": copy its sections, apply its relocations, give back its entry point and gp. Returns the first free address after it, 0 if the file is bad. */
static u32 load_irx(const u8 *d, u32 len, u32 base, u32 *entry_out, u32 *gp_out) {
    u32 shoff = rd32(d + 0x20); int shnum = rd16(d + 0x30);
    if (shoff + 40u * shnum > len) return 0;
    u32 end = 0;
    for (int i = 0; i < shnum; i++) {            /* copy the loadable sections */
        const u8 *s = d + shoff + 40 * i;
        u32 type = rd32(s + 4), addr = rd32(s + 12), off = rd32(s + 16), size = rd32(s + 20);
        if (type == 0x70000080) {                 /* .iopmod: entry at +4, gp at +8 */
            *entry_out = rd32(d + off + 4) + base; *gp_out = rd32(d + off + 8) + base;
        }
        if (type == 1 && addr + size > 0 && (rd32(s + 8) & 2)) {       /* PROGBITS, ALLOC */
            memcpy(RAM + base + addr, d + off, size); if (addr + size > end) end = addr + size;
        }
        if (type == 8) { memset(RAM + base + addr, 0, size); if (addr + size > end) end = addr + size; }
    }
    for (int i = 0; i < shnum; i++) {            /* relocations */
        const u8 *s = d + shoff + 40 * i;
        if (rd32(s + 4) != 9) continue;          /* SHT_REL */
        u32 off = rd32(s + 16), size = rd32(s + 20);
        for (u32 k = 0; k + 8 <= size; k += 8) {
            u32 where = rd32(d + off + k) + base, info = rd32(d + off + k + 4), t = info & 0xFF;
            u32 w = R32(where);
            if (t == 2) W32(where, w + base);                                     /* R_MIPS_32 */
            else if (t == 4) W32(where, (w & 0xFC000000) | ((w + (base >> 2)) & 0x03FFFFFF));   /* R_MIPS_26 */
            else if (t == 5) {                                                    /* R_MIPS_HI16 + its LO16 */
                u32 k2 = k + 8; u32 lo = 0;
                for (; k2 + 8 <= size; k2 += 8) if ((rd32(d + off + k2 + 4) & 0xFF) == 6) { lo = R32(rd32(d + off + k2) + base); break; }
                s32 full = (s32)((w & 0xFFFF) << 16) + (s16)(lo & 0xFFFF) + (s32)base;
                u32 hi = ((u32)full >> 16) + (((u32)full >> 15) & 1);
                W32(where, (w & 0xFFFF0000) | (hi & 0xFFFF));
            }
            else if (t == 6) W32(where, (w & 0xFFFF0000) | ((w + base) & 0xFFFF));   /* R_MIPS_LO16 */
            else if (rt_verbose) fprintf(stderr, "[iopcpu] relocation type %u not handled\n", t);
        }
    }
    /* import stub tables: 0x41E00000, 0, version, name[8], then "jr ra; li zero,N" pairs */
    for (u32 a = base; a + 20 < base + end; a += 4) {
        if (R32(a) != 0x41E00000) continue;
        char lib[9] = {0}; memcpy(lib, RAM + a + 12, 8);
        u32 j = a + 20;
        while (R32(j) == 0x03E00008 && nstubs < 128) {
            Stub *st = &stubs[nstubs++]; st->addr = j; memcpy(st->lib, lib, 9); st->fn = R32(j + 4) & 0xFFFF;
            if (j < stub_lo) stub_lo = j; if (j + 8 > stub_hi) stub_hi = j + 8;
            j += 8;
        }
        a = j - 4;
    }
    return end;
}

/* ------------------------------------------------------------ helpers */
static u32 arg(int i) { return i < 4 ? cpu.r[4 + i] : R32(cpu.r[29] + 16 + 4 * (i - 4)); }
/* a free IOP thread slot, or -1 */
static int new_thread_slot(void) { for (int i = 1; i < NTH; i++) if (th[i].state == TH_FREE) return i; return -1; }
/* memory for the driver from the IOP heap area (64-byte steps; never freed) */
static u32 halloc(u32 n) {
    u32 a = (heap_top + 63) & ~63u;
    if (a + n > HEAP_HI) { fprintf(stderr, "[iopcpu] IOP heap full (%u bytes asked)\n", n); return 0; }
    heap_top = a + n; return a;
}
/* the running IOP thread stops (sleeping / waiting); the scheduler picks another at the next chance */
static void block(int state) { th[cur].state = state; need_resched = 1; }
/* make a sleeping IOP thread ready again */
static void wake(int t) {
    if (t <= 0 || t >= NTH) return;
    static int lg = -1; if (lg < 0) lg = RT_ENV("DDRX_IOPLOG") != 0;
    if (lg) fprintf(stderr, "[iopcpu] wake t%d state %d\n", t, th[t].state);
    if (th[t].state == TH_SLEEP) { th[t].state = TH_READY; need_resched = 1; }
    else th[t].wakeups++;
}

/* ------------------------------------------------------------ HLE: one import call.
 * Returns the value for v0. May block the current thread (block()). */
static u32 hle(const Stub *st) {
    const char *L = st->lib; int n = st->fn;
    { static int nl, lg = -1; if (lg < 0) lg = RT_ENV("DDRX_IOPLOG") != 0; if (lg && nl++ < 300 && strcmp(L, "libsd")) fprintf(stderr, "[iopcpu] t%d %s %d (%X %X %X %X) ra %06X\n", cur, L, n, arg(0), arg(1), arg(2), arg(3), cpu.r[31]); }
    if (!strcmp(L, "libsd")) { u32 a[8]; for (int i = 0; i < 8; i++) a[i] = arg(i); return rt_spu2_libsd(n, a, arg); }
    if (!strcmp(L, "intrman")) {
        if (n == 17) { if (arg(0)) W32(arg(0), 0); return 0; }             /* CpuSuspendIntr(&state) */
        if (n == 18) return 0;                                             /* CpuResumeIntr */
    }
    if (!strcmp(L, "sysmem")) {
        if (n == 4) return halloc(arg(1));                                 /* AllocSysMemory(mode, size, addr) */
        if (n == 5) return 0;                                              /* FreeSysMemory (bump heap: kept) */
        if (n == 7 || n == 8) return HEAP_HI - heap_top;                   /* QueryMaxFree / QueryTotalFree */
        if (n == 14) return 0;                                             /* Kprintf */
    }
    if (!strcmp(L, "stdio") && n == 4) {                                   /* printf: show the format only */
        if (rt_verbose) { char b[128]; int i = 0; u32 p = arg(0); while (i < 127 && R8(p)) b[i++] = R8(p++); b[i] = 0; fprintf(stderr, "[sddrv] %s", b); }
        return 0;
    }
    if (!strcmp(L, "sysclib") && n == 14) {                                /* memset(dst, c, n) */
        u32 d = arg(0), c = arg(1), len = arg(2); for (u32 i = 0; i < len; i++) W8(d + i, c); return d;
    }
    if (!strcmp(L, "sifman")) {
        if (n == 7) {                                                      /* sceSifSetDma(list, count): IOP -> EE */
            u32 list = arg(0), cnt = arg(1);
            for (u32 i = 0; i < cnt; i++) {
                u32 src = R32(list + 16 * i), dst = R32(list + 16 * i + 4), sz = R32(list + 16 * i + 8);
                for (u32 k = 0; k < sz; k++) MW8(dst + k, R8(src + k));
            }
            return 1;
        }
        if (n == 8) return (u32)-1;                                        /* sceSifDmaStat: finished */
    }
    if (!strcmp(L, "sifcmd")) {
        switch (n) {
        case 14: return 0;                                                 /* sceSifInitRpc */
        case 17: {                                                         /* sceSifRegisterRpc(sd, sid, func, buf, cfunc, cbuf, qd) */
            for (int i = 0; i < 8; i++) if (!rserv[i].used) {
                rserv[i] = (RServ){ 1, arg(1), arg(2), arg(3), arg(6) };
                if (rt_verbose) fprintf(stderr, "[iopcpu] RPC server %08X func %06X buffer %06X\n", arg(1), arg(2), arg(3));
                break;
            }
            return 0; }
        case 18: return 0;                                                 /* sceSifCheckStatRpc: done */
        case 19: W32(arg(0) + 0, arg(1)); return 0;                        /* sceSifSetRpcQueue(qd, thid): qd->thread_id */
        case 22: th[cur].rpc_q = arg(0); th[cur].rpc_req = -1; block(TH_RPC); return 0;   /* sceSifRpcLoop(qd) */
        case 23: {                                                         /* sceSifGetOtherData(rd, src_ee, dst_iop, size, mode) */
            u32 src = arg(1), dst = arg(2), sz = arg(3);
            for (u32 k = 0; k < sz; k++) W8(dst + k, MR8(src + k));
            return 0; }
        case 24: case 25: return 0;                                        /* RemoveRpc / RemoveRpcQueue */
        }
    }
    if (!strcmp(L, "thbase")) {
        switch (n) {
        case 4: {                                                          /* CreateThread(param): attr option entry stacksize prio */
            u32 p = arg(0); int t = new_thread_slot(); if (t < 0) return (u32)-400;
            memset(&th[t], 0, sizeof th[t]);
            th[t].state = TH_DORMANT; th[t].entry = R32(p + 8); th[t].stacksize = R32(p + 12); th[t].prio = R32(p + 16);
            th[t].stack = halloc(th[t].stacksize); th[t].gp = cpu.r[28]; th[t].rpc_req = -1;
            return t; }
        case 5: if (arg(0) < NTH) th[arg(0)].state = TH_FREE; return 0;    /* DeleteThread */
        case 6: case 7: {                                                  /* StartThread(thid, arg) */
            int t = arg(0); if (t <= 0 || t >= NTH || th[t].state != TH_DORMANT) return (u32)-414;
            memset(&th[t].ctx, 0, sizeof th[t].ctx);
            th[t].ctx.pc = th[t].entry; th[t].ctx.npc = th[t].entry + 4;
            th[t].ctx.r[4] = arg(1); th[t].ctx.r[28] = th[t].gp;
            th[t].ctx.r[29] = (th[t].stack + th[t].stacksize - 16) & ~15u; th[t].ctx.r[31] = RET_THREAD;
            th[t].state = TH_READY; need_resched = 1;
            return 0; }
        case 8: case 9: th[cur].state = TH_DORMANT; need_resched = 1; return 0;   /* ExitThread */
        case 10: if (arg(0) < NTH && th[arg(0)].state != TH_DORMANT) th[arg(0)].state = TH_DORMANT; return 0;   /* TerminateThread */
        case 20: return cur;                                               /* GetThreadId */
        case 24:                                                           /* SleepThread */
            if (th[cur].wakeups) { th[cur].wakeups--; return 0; }
            block(TH_SLEEP); return 0;
        case 25: case 26: wake(arg(0)); return 0;                          /* (i)WakeupThread */
        case 33:                                                           /* DelayThread(usec) */
            th[cur].delay_until = iop_clock + (unsigned long long)arg(0) * 36864 / 1000;
            block(TH_DELAY); return 0;
        case 35: {                                                         /* SetAlarm(clock*, handler, arg) */
            unsigned long long dt = R32(arg(0)) | ((unsigned long long)R32(arg(0) + 4) << 32);
            for (int i = 0; i < 16; i++) if (!alarms[i].used) { alarms[i] = (Alarm){ 1, iop_clock + dt, arg(1), arg(2) }; return 0; }
            return (u32)-1; }
        case 37:                                                           /* CancelAlarm(handler, arg) */
            for (int i = 0; i < 16; i++) if (alarms[i].used && alarms[i].handler == arg(0) && alarms[i].arg == arg(1)) alarms[i].used = 0;
            return 0;
        case 39: {                                                         /* USec2SysClock(usec, clock*) */
            unsigned long long c = (unsigned long long)arg(0) * 36864 / 1000;
            W32(arg(1), (u32)c); W32(arg(1) + 4, (u32)(c >> 32)); return 0; }
        }
    }
    static int warned; if (warned++ < 20) fprintf(stderr, "[iopcpu] TODO import %s %d\n", L, n);
    return 0;
}

/* ------------------------------------------------------------ the interpreter.
 * Runs until 'budget' instructions, or the current thread blocks, or the PC reaches
 * 'stop' (a magic return address). Returns 1 if it reached 'stop'. */
static int run(long budget, u32 stop) {
    u32 *r = cpu.r;
    while (budget-- > 0) {
        u32 pc = cpu.pc;
        if (pc == stop) return 1;
        if (pc >= stub_lo && pc < stub_hi) {                               /* import call */
            const Stub *st = 0;
            for (int i = 0; i < nstubs; i++) if (stubs[i].addr == pc) { st = &stubs[i]; break; }
            u32 ra = r[31];
            cpu.pc = ra; cpu.npc = ra + 4;
            u32 v = st ? hle(st) : 0;
            r[2] = v;
            if (need_resched && !in_intr) return 0;
            continue;
        }
        if (pc == RET_THREAD) { th[cur].state = TH_DORMANT; need_resched = 1; return 0; }
        if (pc >= MAGIC) { fprintf(stderr, "[iopcpu] stray return to %06X\n", pc); return 1; }
        u32 w = R32(pc);
        cpu.pc = cpu.npc; cpu.npc += 4;
        u32 op = w >> 26, rs = (w >> 21) & 31, rt = (w >> 16) & 31, rd = (w >> 11) & 31, sa = (w >> 6) & 31;
        u32 imm = w & 0xFFFF; s32 simm = (s16)imm;
        u32 btarget = pc + 4 + (simm << 2);
        switch (op) {
        case 0x00:
            switch (w & 63) {
            case 0x00: r[rd] = r[rt] << sa; break;
            case 0x02: r[rd] = r[rt] >> sa; break;
            case 0x03: r[rd] = (u32)((s32)r[rt] >> sa); break;
            case 0x04: r[rd] = r[rt] << (r[rs] & 31); break;
            case 0x06: r[rd] = r[rt] >> (r[rs] & 31); break;
            case 0x07: r[rd] = (u32)((s32)r[rt] >> (r[rs] & 31)); break;
            case 0x08: cpu.npc = r[rs]; break;
            case 0x09: { u32 t = r[rs]; r[rd] = pc + 8; cpu.npc = t; break; }
            case 0x0C: case 0x0D: fprintf(stderr, "[iopcpu] syscall/break at %06X\n", pc); break;
            case 0x10: r[rd] = cpu.hi; break;
            case 0x11: cpu.hi = r[rs]; break;
            case 0x12: r[rd] = cpu.lo; break;
            case 0x13: cpu.lo = r[rs]; break;
            case 0x18: { long long p = (long long)(s32)r[rs] * (s32)r[rt]; cpu.lo = (u32)p; cpu.hi = (u32)(p >> 32); break; }
            case 0x19: { unsigned long long p = (unsigned long long)r[rs] * r[rt]; cpu.lo = (u32)p; cpu.hi = (u32)(p >> 32); break; }
            case 0x1A: { s32 a = r[rs], b = r[rt];
                if (b == 0) { cpu.lo = a >= 0 ? 0xFFFFFFFF : 1; cpu.hi = a; }
                else if (a == (s32)0x80000000 && b == -1) { cpu.lo = a; cpu.hi = 0; }
                else { cpu.lo = a / b; cpu.hi = a % b; } break; }
            case 0x1B: { u32 a = r[rs], b = r[rt];
                if (b == 0) { cpu.lo = 0xFFFFFFFF; cpu.hi = a; } else { cpu.lo = a / b; cpu.hi = a % b; } break; }
            case 0x20: case 0x21: r[rd] = r[rs] + r[rt]; break;
            case 0x22: case 0x23: r[rd] = r[rs] - r[rt]; break;
            case 0x24: r[rd] = r[rs] & r[rt]; break;
            case 0x25: r[rd] = r[rs] | r[rt]; break;
            case 0x26: r[rd] = r[rs] ^ r[rt]; break;
            case 0x27: r[rd] = ~(r[rs] | r[rt]); break;
            case 0x2A: r[rd] = (s32)r[rs] < (s32)r[rt]; break;
            case 0x2B: r[rd] = r[rs] < r[rt]; break;
            default: fprintf(stderr, "[iopcpu] bad special %08X at %06X\n", w, pc); break;
            }
            break;
        case 0x01: {
            int link = (rt & 0x1E) == 0x10, ge = rt & 1;
            int take = ge ? (s32)r[rs] >= 0 : (s32)r[rs] < 0;
            if (link) r[31] = pc + 8;
            if (take) cpu.npc = btarget;
            break; }
        case 0x02: cpu.npc = (pc & 0xF0000000) | ((w & 0x03FFFFFF) << 2); break;
        case 0x03: r[31] = pc + 8; cpu.npc = (pc & 0xF0000000) | ((w & 0x03FFFFFF) << 2); break;
        case 0x04: if (r[rs] == r[rt]) cpu.npc = btarget; break;
        case 0x05: if (r[rs] != r[rt]) cpu.npc = btarget; break;
        case 0x06: if ((s32)r[rs] <= 0) cpu.npc = btarget; break;
        case 0x07: if ((s32)r[rs] > 0) cpu.npc = btarget; break;
        case 0x08: case 0x09: r[rt] = r[rs] + simm; break;
        case 0x0A: r[rt] = (s32)r[rs] < simm; break;
        case 0x0B: r[rt] = r[rs] < (u32)simm; break;
        case 0x0C: r[rt] = r[rs] & imm; break;
        case 0x0D: r[rt] = r[rs] | imm; break;
        case 0x0E: r[rt] = r[rs] ^ imm; break;
        case 0x0F: r[rt] = imm << 16; break;
        case 0x10: break;                                                  /* COP0 (mfc0/mtc0/rfe): not needed */
        case 0x20: r[rt] = (u32)(s8)R8(r[rs] + simm); break;
        case 0x21: r[rt] = (u32)(s16)R16(r[rs] + simm); break;
        case 0x22: { u32 a = r[rs] + simm, sh = (a & 3) * 8, m = R32(a & ~3u);
            r[rt] = (r[rt] & (0x00FFFFFFu >> sh)) | (m << (24 - sh)); break; }       /* lwl */
        case 0x23: r[rt] = R32(r[rs] + simm); break;
        case 0x24: r[rt] = R8(r[rs] + simm); break;
        case 0x25: r[rt] = R16(r[rs] + simm); break;
        case 0x26: { u32 a = r[rs] + simm, sh = (a & 3) * 8, m = R32(a & ~3u);
            r[rt] = (r[rt] & ~(0xFFFFFFFFu >> sh)) | (m >> sh); break; }               /* lwr */
        case 0x28: W8(r[rs] + simm, r[rt]); break;
        case 0x29: W16(r[rs] + simm, r[rt]); break;
        case 0x2A: { u32 a = r[rs] + simm, sh = (a & 3) * 8, m = R32(a & ~3u);
            W32(a & ~3u, (m & ~(0xFFFFFFFFu >> (24 - sh))) | (r[rt] >> (24 - sh))); break; }   /* swl */
        case 0x2B: W32(r[rs] + simm, r[rt]); break;
        case 0x2E: { u32 a = r[rs] + simm, sh = (a & 3) * 8, m = R32(a & ~3u);
            W32(a & ~3u, (m & ~(0xFFFFFFFFu << sh)) | (r[rt] << sh)); break; }      /* swr */
        default: fprintf(stderr, "[iopcpu] bad op %08X at %06X\n", w, pc); break;
        }
        r[0] = 0;
    }
    return 0;
}

/* ------------------------------------------------------------ scheduling */
static int pick(void) {
    int best = -1;
    for (int i = 1; i < NTH; i++) {
        if (th[i].state == TH_DELAY && iop_clock >= th[i].delay_until) th[i].state = TH_READY;
        if (th[i].state == TH_RPC && th[i].rpc_req < 0 && rq_head != rq_tail) {
            RReq *q = &rreq[rq_head & 63];
            if (rserv[q->server].qd == (u32)th[i].rpc_q) {               /* hand it the request */
                rq_head++;
                Thread *t = &th[i]; RServ *s = &rserv[q->server];
                t->rpc_req = q->ee_req;
                t->ctx.r[4] = q->fno; t->ctx.r[5] = s->buff; t->ctx.r[6] = q->size;
                t->ctx.r[31] = RET_RPC; t->ctx.pc = s->func; t->ctx.npc = s->func + 4;
                t->state = TH_READY;
            }
        }
        if (th[i].state == TH_READY && (best < 0 || th[i].prio < th[best].prio)) best = i;
    }
    return best;
}

/* Run IOP threads until every thread waits. */
static void schedule(void) {
    for (int rounds = 0; rounds < 1000; rounds++) {
        int t = pick();
        if (t < 0) return;
        cur = t; cpu = th[t].ctx; need_resched = 0;
        int hit = run(4000000, RET_RPC);
        if (hit && cpu.pc == RET_RPC) {                                    /* server function returned */
            int req = th[t].rpc_req; u32 ret = cpu.r[2];
            th[t].rpc_req = -1; th[t].state = TH_RPC;
            th[t].ctx = cpu;
            rt_iop_rpc_done(req, ret);
            continue;
        }
        th[t].ctx = cpu;
        if (!need_resched && th[t].state == TH_READY) {                    /* ran out of budget: let others run */
            static int warned; if (warned++ < 5) fprintf(stderr, "[iopcpu] thread %d busy at %06X\n", t, cpu.pc);
            return;
        }
    }
    cur = -1;
}

/* Call a function in interrupt context (alarm handler, DMA handler). */
static u32 call_intr(u32 fn, u32 a0, u32 a1) {
    Cpu save = cpu; int savecur = cur;
    memset(&cpu, 0, sizeof cpu);
    cpu.r[4] = a0; cpu.r[5] = a1; cpu.r[28] = save.r[28];
    static u32 istack; if (!istack) istack = halloc(0x2000);
    cpu.r[29] = istack + 0x2000 - 16; cpu.r[31] = RET_INTR; cpu.pc = fn; cpu.npc = fn + 4;
    in_intr = 1;
    run(1000000, RET_INTR);
    in_intr = 0;
    u32 v = cpu.r[2];
    cpu = save; cur = savecur;
    return v;
}

/* ------------------------------------------------------------ outside interface */
int rt_iopcpu_loaded(void) { return loaded; }

/* Load and start an IRX (only the sound driver goes through here). */
int rt_iopcpu_load(const u8 *data, u32 len) {
    if (loaded) return 1;
    if (len < 0x40 || memcmp(data, "\x7F" "ELF", 4)) return 0;
    u32 entry = 0, gp = 0;
    u32 end = load_irx(data, len, IRX_BASE, &entry, &gp);
    if (!end || !entry) return 0;
    if (IRX_BASE + end > HEAP_LO) { fprintf(stderr, "[iopcpu] driver too big\n"); return 0; }
    loaded = 1;
    if (rt_verbose) fprintf(stderr, "[iopcpu] sound driver loaded at %06X, %u bytes, entry %06X, %d imports\n", IRX_BASE, end, entry, nstubs);
    /* run the module entry (argc = 0) on a boot thread */
    th[1] = (Thread){ 0 };
    th[1].state = TH_READY; th[1].prio = 8; th[1].rpc_req = -1;
    th[1].stacksize = 0x1000; th[1].stack = halloc(0x1000);
    th[1].ctx.pc = entry; th[1].ctx.npc = entry + 4; th[1].ctx.r[28] = gp;
    th[1].ctx.r[29] = th[1].stack + 0x1000 - 16; th[1].ctx.r[31] = RET_THREAD;
    th[1].ctx.r[4] = 0;
    schedule();
    return 1;
}

/* iop.c: did the driver itself register this RPC service (then calls go to the driver's own code, not to C) */
int rt_iopcpu_has_server(u32 sid, u32 *buff) {
    for (int i = 0; i < 8; i++) if (rserv[i].used && rserv[i].sid == sid) { if (buff) *buff = rserv[i].buff; return 1; }
    return 0;
}

/* An EE RPC call for one of the driver's servers. iop.c gets rt_iop_rpc_done(req, ret)
 * when the driver's function returns. */
void rt_iopcpu_rpc(u32 sid, u32 fno, u32 size, int ee_req) {
    for (int i = 0; i < 8; i++) if (rserv[i].used && rserv[i].sid == sid) {
        rreq[rq_tail++ & 63] = (RReq){ 1, i, fno, size, ee_req };
        if (RT_ENV("DDRX_SDLOG")) { fprintf(stderr, "[iopcpu] call %08X fn %u size %u:", sid, fno, size);
            for (u32 k = 0; k < size && k < (RT_ENV("DDRX_SDLOG")[0]==50 ? 400 : 48); k += 4) fprintf(stderr, " %08X", R32(rserv[i].buff + k)); fputc('\n', stderr); }
        schedule();
        return;
    }
}

/* Advance IOP time; fire alarms; run threads. Called by the mixer (spu2.c). */
void rt_iopcpu_advance(u32 clocks) {
    if (!loaded) return;
    static int lg = -1; if (lg < 0) lg = RT_ENV("DDRX_IOPLOG") != 0;
    if (lg && (iop_clock / 36864000) != ((iop_clock + clocks) / 36864000)) {
        fprintf(stderr, "[iopcpu] %llus:", (iop_clock + clocks) / 36864000);
        for (int i = 1; i < NTH; i++) if (th[i].state) fprintf(stderr, " t%d=%d@%06X", i, th[i].state, th[i].ctx.pc);
        for (int i = 0; i < 16; i++) if (alarms[i].used) fprintf(stderr, " alarm due %llu", alarms[i].due);
        fputc('\n', stderr);
    }
    iop_clock += clocks;
    int fired = 0;
    for (int i = 0; i < 16; i++) if (alarms[i].used && iop_clock >= alarms[i].due) {
        u32 next = call_intr(alarms[i].handler, alarms[i].arg, 0);
        if (next) alarms[i].due += next < 100 ? 100 : next; else alarms[i].used = 0;
        fired = 1;
    }
    int delayed = 0;
    for (int i = 1; i < NTH; i++) if (th[i].state == TH_DELAY && iop_clock >= th[i].delay_until) delayed = 1;
    if (fired || delayed || need_resched) schedule();
}

/* A DMA-end handler (sceSdSetTransIntrHandler) - called by spu2.c. */
void rt_iopcpu_intr(u32 fn, u32 a0, u32 a1) {
    if (!fn) return;
    call_intr(fn, a0, a1);
    if (need_resched) schedule();
}

/* For spu2.c: IOP memory access. */
u8 *rt_iopcpu_mem(u32 a) { return RAM + (a & 0x1FFFFF); }
