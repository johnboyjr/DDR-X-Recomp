/* DDR X recomp runtime - the IOP side, done in C ("HLE").
 *
 * The EE talks to the IOP by DMA-ing SIF command packets (SifSetDma). Here we read
 * those packets, answer them the way the IOP's sifcmd/sifrpc would, and send replies
 * back into the EE's receive buffer, raising the EE's SIF0 DMA interrupt (channel 5).
 * RPC servers (file loading, CD, pad, memory card, sound) are C functions keyed by
 * server id. Anything not done yet is logged and answered with zeros.
 *
 * Packet layouts are the standard SIF ones (SifCmdHeader + SifRpc*Pkt).
 */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>

extern int rt_verbose;
void rt_raise_dmac(int ch);                    /* kernel.c */

/* ------------------------------------------------------------ IOP memory (fake 2 MB) */
static u8 iop_ram[0x200000];
u8 *rt_iop_ram = iop_ram;                       /* shared with iopcpu.c (the sound driver) */
static u32 iop_alloc_top = 0x100000;           /* simple bump allocator for buffers we hand out */
static u32 iop_alloc(u32 n) { u32 a = iop_alloc_top; iop_alloc_top += (n + 63) & ~63u; return a; }
/* read / write a 32-bit word of IOP memory (addresses wrap inside the 2 MB) */
static inline u32 IR32(u32 a) { u32 v; memcpy(&v, iop_ram + (a & 0x1FFFFF), 4); return v; }
/* write a word into IOP memory */
static inline void IW32(u32 a, u32 v) { memcpy(iop_ram + (a & 0x1FFFFF), &v, 4); }

/* ------------------------------------------------------------ SIF command ids */
#define CMD_CHANGE_SADDR 0x80000000u
#define CMD_SET_SREG     0x80000001u
#define CMD_INIT_CMD     0x80000002u
#define CMD_RESET_CMD    0x80000003u
#define CMD_RPC_END      0x80000008u
#define CMD_RPC_BIND     0x80000009u
#define CMD_RPC_CALL     0x8000000Au
#define CMD_RPC_RDATA    0x8000000Cu

static u32 ee_pktbuf;                            /* EE receive buffer (from INIT_CMD opt 0) */

/* ---- replies queued for the EE; one packet per SIF0 interrupt, like the hardware */
typedef struct { u32 w[32]; int size; } Pkt;
static Pkt outq[64]; static int out_head, out_tail;
/* queue a packet for the EE (up to 64 waiting); it is delivered at the game's next interrupt point */
static void send_ee(const u32 *w, int size) {
    Pkt *p = &outq[out_tail++ & 63];
    memcpy(p->w, w, size); p->size = size;
    rt_poll_count = 1;                           /* deliver at the next interrupt point */
}
/* kernel.c: is a packet waiting / hand the next one over: copy it into the EE's receive buffer and raise the SIF0 DMA interrupt, but only once the EE has taken the previous one */
int rt_iop_pending(void) { return out_head != out_tail; }
void rt_iop_deliver(void) {
    if (out_head == out_tail || !ee_pktbuf) return;
    if (MR8(ee_pktbuf) != 0) return;              /* EE hasn't taken the last one yet */
    Pkt *p = &outq[out_head++ & 63];
    static int lg = -1; if (lg < 0) lg = RT_ENV("DDRX_SIFLOG") != 0;
    if (lg) fprintf(stderr, "[iop] -> EE cid %08X (%08X)\n", p->w[2], p->w[8]);
    for (int i = 0; i < p->size / 4; i++) MW32(ee_pktbuf + 4 * i, p->w[i]);
    rt_raise_dmac(5);
}

/* ------------------------------------------------------------ RPC servers */
typedef int (*RpcFn)(u32 sid, int fno, u8 *in, int insz, u8 *out, int outsz);
typedef struct { u32 sid; const char *name; RpcFn fn; u32 buff; } Server;
static int rpc_loadfile(u32, int, u8 *, int, u8 *, int);
static int rpc_unknown(u32, int, u8 *, int, u8 *, int);
/* ---- controllers (old padman, servers 0x80000100/0x80000101).
 * The game's libpad sends a 128-byte command buffer: word 0 = command, word 1 port,
 * word 2 slot, word 4 = EE pad area (2 frames of 128 bytes); the result is word 3.
 * Command 1 = PortOpen. Each VSync the IOP writes the pad frames into EE memory;
 * frame layout (from the game's libpad, 0x123250 / 0x123028): +0 data[32]
 * (0 = ok, 0x41 = digital pad, then buttons active-low), +88 frame counter,
 * +112 state (6 = stable), +113 request state (0 = done). */
static u32 pad_area[2];
static int pad_vsync_cb;     /* command 0x18 word1=1: game wants a SIF command 0x80000019 every frame */
static u16 pad_buttons[2] = { 0xFFFF, 0xFFFF };   /* active-low */
void rt_pad_set(int port, u16 pressed_mask) { pad_buttons[port & 1] = ~pressed_mask; }
u16 rt_pad_inject[2];                                   /* buttons pressed for the player by the runtime itself (wheels.c: a cursor nudge), added to the live ones */
/* the pad service (libpad): word 0 = command. 1 = open a port (remember the game's 256-byte pad area), 0x18 = the per-frame callback, 0x12 = module version; everything else just answers "ok" */
static int rpc_pad(u32 sid, int fno, u8 *in, int insz, u8 *out, int outsz) {
    u32 w[32] = {0}; memcpy(w, in, insz < 128 ? insz : 128);
    if (w[0] == 1 && w[1] < 2) { pad_area[w[1]] = w[4]; if (rt_verbose) fprintf(stderr, "[pad] port %u opened, area %08X\n", w[1], w[4]); }
    if (w[0] == 0x18) pad_vsync_cb = w[1];
    w[3] = 1;                                     /* success */
    if (w[0] == 0x12) w[3] = 0x400;               /* module version: the game's libpad needs major 4 (check at 0x122A10) */
    memcpy(out, w, outsz < 128 ? outsz : 128);
    return outsz;
}
/* scripted input for testing: DDRX_INPUT="frame:mask,frame:mask,..." holds 'mask' for 8
 * frames starting at VSync 'frame'. Masks (pressed bits): 0x0008 START 0x0010 UP 0x0020 RIGHT
 * 0x0040 DOWN 0x0080 LEFT 0x4000 CROSS 0x2000 CIRCLE 0x1000 TRIANGLE 0x8000 SQUARE.
 * Also (automatic song tests): "rP@F-G:mask" presses mask every P frames from frame F to G (or
 * until the trigger), "tN:mask" presses N frames after the trigger. The trigger is the first disc
 * read inside DDRX_TRIGGER="firstLSN-lastLSN" (cdvd.c sets rt_input_trigger). */
#include "plat.h"
u32 rt_input_trigger;
/* this frame's buttons for both players: the real keyboard / pads, or for tests the DDRX_INPUT script ("frame:mask" presses, r = repeating, t = counted from the DDRX_TRIGGER disc read) */
static void scripted_input(u32 frame) {
    const char *s = RT_ENV("DDRX_INPUT");
    extern void rt_ghost_pads(const u16 b[2], u16 inj[2]);   /* rt.c: the ghost (records held arrows; on its side: your buttons outside songs, its held arrows in them) */
    if (!s) { u16 b[2] = { (u16)(plat_buttons(0) | rt_pad_inject[0]), (u16)(plat_buttons(1) | rt_pad_inject[1]) }, inj[2];
              rt_ghost_pads(b, inj); rt_pad_set(0, b[0] | inj[0]); rt_pad_set(1, b[1] | inj[1]); return; }   /* live keyboard / pads (player 2: second pad) */
    u16 m = 0; static u32 tf; if (rt_input_trigger && !tf) tf = frame;   /* trigger, in this counter's frames */
    while (*s) {
        char kind = 0; if (*s == 'r' || *s == 't') kind = *s++;
        u32 f = strtoul(s, (char **)&s, 10), from = 0;
        u32 until = 0xFFFFFFFF;
        if (kind == 'r' && *s == '@') { s++; from = strtoul(s, (char **)&s, 10); if (*s == '-') { s++; until = strtoul(s, (char **)&s, 10); } }
        if (*s != ':') break;
        s++;
        u32 mask = strtoul(s, (char **)&s, 16);
        if (!kind && frame >= f && frame < f + 8) m |= mask;
        if (kind == 'r' && !rt_input_trigger && f && frame >= from && frame < until && (frame - from) % f < 8) m |= mask;
        if (kind == 't' && tf && frame >= tf + f && frame < tf + f + 8) m |= mask;
        if (*s == ',') s++; else break;
    }
    rt_pad_set(0, m | rt_pad_inject[0]);
    { extern int rt_opt_ghost; if (rt_opt_ghost) { u16 b[2] = { (u16)(m | rt_pad_inject[0]), rt_pad_inject[1] }, inj[2];   /* (tests: the ghost too; the script plays P1) */
        rt_ghost_pads(b, inj); rt_pad_set(0, b[0] | inj[0]); rt_pad_set(1, b[1] | inj[1]); } }
}
/* once per frame: read the buttons and write each open port's pad area the way the IOP pad driver would (state, digital buttons active-low) */
void rt_pad_vblank(void) {
    static u32 frame;
    frame++;
    scripted_input(frame);
    /* per-frame notice to the game's libpad (handler 0x122A80 calls its callback with word 3 = frame) */
    if (pad_vsync_cb) { u32 p[4] = { 0x10, 0, 0x80000019, frame }; send_ee(p, 16); }
    for (int p = 0; p < 2; p++) {
        u32 a = pad_area[p]; if (!a) continue;
        for (int f = 0; f < 2; f++) {
            u32 b = a + f * 128;
            if (p == 0 || p == 1) {                    /* both players: a DualShock 2 in digital mode */
                MW8(b + 0, 0); MW8(b + 1, 0x41); MW16(b + 2, pad_buttons[p]);
                MW32(b + 88, frame * 2 + f); MW32(b + 96, 32); MW8(b + 103, 1);
                MW8(b + 112, 6); MW8(b + 113, 0); MW8(b + 114, 1);
                /* mode info read by scePadInfoMode (0x123678): a DualShock 2 in digital mode.
                 * +80 mode table (0x41 digital, 0x73 analog), +100 mode config, +101 current mode id,
                 * +104 number of modes, +105 current mode offset, +106 actuators (none) */
                MW16(b + 80, 0x41); MW16(b + 82, 0x73);
                MW8(b + 100, 2); MW8(b + 101, 0x41); MW8(b + 104, 2); MW8(b + 105, 0); MW8(b + 106, 0);
            } else {                              /* second controller: not connected */
                MW32(b + 88, frame * 2 + f); MW8(b + 112, 0); MW8(b + 113, 0);
            }
        }
    }
}
/* memory card server (mcserv). First pass: the card slots are empty.
 * fn 0xFE = init: out {result, mcserv version, mcman version}; the game's libmc
 * refuses old versions, so the game needs mcserv >= 522 and mcman >= 526 (checked at 0x124238 / 0x12427C); we report 0x210 for both. */
static int rpc_mcserv(u32 sid, int fno, u8 *in, int insz, u8 *out, int outsz) {
    memset(out, 0, outsz);
    if (fno == 0xFE) { u32 r[3] = { 0, 0x210, 0x210 }; memcpy(out, r, outsz < 12 ? outsz : 12); return outsz; }
    u32 w[12] = {0}; memcpy(w, in, insz < 48 ? insz : 48);
    extern int rt_mc_call(int fno, u32 *w, u8 *in, int insz, u8 *out, int outsz);
    int r = rt_mc_call(fno, w, in, insz, out, outsz);
    if (r != -9999) { if (outsz >= 4) memcpy(out, &r, 4); return outsz; }
    static int n; if (n++ < 40 && rt_verbose) { fprintf(stderr, "[mc] TODO fn %d in %d out %d:", fno, insz, outsz);
        for (int i = 0; i < insz && i < 64; i += 4) { u32 v; memcpy(&v, in + i, 4); fprintf(stderr, " %08X", v); } fputc('\n', stderr); }
    if (outsz >= 4) { u32 r = (u32)-10; memcpy(out, &r, 4); }   /* no card */
    return outsz;
}
/* iopheap (sceSifAllocIopHeap): fn 1 alloc(size) -> IOP address, fn 2 free (kept).
 * Memory comes from the same pool as our server buffers (0x100000 up). */
static int rpc_iopheap(u32 sid, int fno, u8 *in, int insz, u8 *out, int outsz) {
    u32 v = 0, size; memcpy(&size, in, 4);
    if (fno == 1) { v = iop_alloc(size); if (v + size > 0x200000) { fprintf(stderr, "[iop] IOP heap full\n"); v = 0; } }
    if (rt_verbose && fno == 1) fprintf(stderr, "[iop] IOP heap alloc %X -> %06X\n", size, v);
    memset(out, 0, outsz); if (outsz >= 4) memcpy(out, &v, 4);
    return outsz;
}
static Server servers[64]; static int nserv;
/* the entry for an RPC service id, made on first use: the well-known ids get their C function, the rest get rpc_unknown */
static Server *find_server(u32 sid) {
    for (int i = 0; i < nserv; i++) if (servers[i].sid == sid) return &servers[i];
    Server *s = &servers[nserv++];
    s->sid = sid; s->buff = iop_alloc(0x10000);
    /* well-known Sony server ids */
    switch (sid) {
    case 0x80000006: s->name = "loadfile"; s->fn = rpc_loadfile; break;
    case 0x80000001: s->name = "fileio"; s->fn = rpc_unknown; break;
    case 0x80000003: s->name = "iopheap"; s->fn = rpc_iopheap; break;
    case 0x80000400: s->name = "mcserv"; s->fn = rpc_mcserv; break;
    case 0x80000100: case 0x80000101: s->name = "padman"; s->fn = rpc_pad; break;
    default:
        if (sid >= 0x80000592 && sid <= 0x8000059F) { extern int rt_cdvd_rpc(u32, int, u8 *, int, u8 *, int); s->name = "cdvd"; s->fn = rt_cdvd_rpc; }
        else { s->name = "?"; s->fn = rpc_unknown; }
        break;
    }
    if (rt_verbose) fprintf(stderr, "[iop] server %08X (%s) bound, buffer %06X\n", sid, s->name, s->buff);
    return s;
}

/* a service not written yet: log the call (first 40) and answer zeros */
static int rpc_unknown(u32 sid, int fno, u8 *in, int insz, u8 *out, int outsz) {
    static int n;
    if (n++ < 40 && rt_verbose) {
        fprintf(stderr, "[iop] TODO rpc %08X fn %d in %d out %d :", sid, fno, insz, outsz);
        for (int i = 0; i < insz && i < 32; i += 4) { u32 v; memcpy(&v, in + i, 4); fprintf(stderr, " %08X", v); }
        fputc('\n', stderr);
    }
    memset(out, 0, outsz);
    return outsz;
}

/* loadfile (sceSifLoadModule): we don't run IRX code - every module is "loaded" OK
 * and its services are provided by this file. */
static int rpc_loadfile(u32 sid, int fno, u8 *in, int insz, u8 *out, int outsz) {
    if (fno == 255) {          /* version query: the game's libloadfile expects "3100" */
        memset(out, 0, outsz); memcpy(out, "3100", outsz < 4 ? outsz : 4); return outsz;
    }
    const char *path = (const char *)in + 8;
    for (int i = 0; i < insz; i++) if (in[i] == 'c' && !memcmp(in + i, "cdrom0:", 7)) { path = (const char *)in + i; break; }
    if (rt_verbose) fprintf(stderr, "[iop] load module %s (fn %d)\n", path, fno);
    if (strstr(path, "SDDRVIOP")) {             /* the game's sound driver: run it (iopcpu.c), from the disc */
        extern int rt_cdvd_find(const char *, u32 *, u32 *); extern int rt_cdvd_read(u32, u32, u8 *);
        extern int rt_iopcpu_load(const u8 *, u32);
        u32 lsn, size; char p2[128]; int k = 0;
        for (const char *q = path + 7; *q && *q != ';' && k < 127; q++) p2[k++] = *q == '\\' ? '/' : *q;
        p2[k] = 0;
        if (rt_cdvd_find(p2, &lsn, &size)) {
            u8 *buf = malloc((size + 2047) & ~2047u);
            if (buf && rt_cdvd_read(lsn, (size + 2047) / 2048, buf) >= 0 && rt_iopcpu_load(buf, size)) {}
            else fprintf(stderr, "[iop] could not start the sound driver (%s)\n", p2);
            free(buf);
        } else fprintf(stderr, "[iop] sound driver not found on the disc (%s)\n", p2);
    }
    memset(out, 0, outsz);
    /* LOADFILE replies are { result, module result }. Loads return a new module id each time.
     * Stop (7) and unload (8) take the module id in the first word and return that same id
     * (a negative value would be an error), stop with module result 1 = NO_RESIDENT_END
     * ("stopped, can be unloaded"). Every reply used to be id 1, so stopping any module
     * other than the first looked like a failure to the game. */
    static u32 next_id = 0x20;
    u32 id_in = 0; if (insz >= 4) memcpy(&id_in, in, 4);
    u32 r[2] = { 0, 0 };
    if (fno == 7) { r[0] = id_in; r[1] = 1; }
    else if (fno == 8) { r[0] = id_in; }
    else { r[0] = next_id++; }
    fprintf(stderr, "[iop] loadfile function %d (%s) -> %u, %u\n", fno, fno == 7 || fno == 8 ? "module id" : path, r[0], r[1]);
    if (outsz >= 8) memcpy(out, r, 8);
    return outsz;
}

/* ------------------------------------------------------------ incoming packets */
static void rpc_end(u32 *req, u32 cid, u32 server, u32 buff, u32 cbuf) {
    /* SifRpcRendPkt: hdr(4) rec_id pkt_addr rpc_id client cid server buff cbuf */
    u32 w[12] = { 0x30, 0, CMD_RPC_END, 0, req[4], req[5], req[6], req[7], cid, server, buff, cbuf };
    send_ee(w, 0x30);
}

/* calls waiting for the sound driver to answer */
static struct { u32 w[32]; u32 serv, buff; } pend[64]; static int pend_n;
/* iopcpu.c: the game's own sound driver finished call number k - copy its answer from IOP memory to the EE and send the "call done" packet */
void rt_iop_rpc_done(int k, u32 ret) {
    u32 *w = pend[k & 63].w;
    u32 recv = w[10]; int outsz = w[11];
    if (recv && outsz > 0 && ret) for (int i = 0; i < outsz; i++) MW8(recv + i, iop_ram[(ret + i) & 0x1FFFFF]);
    if (ret) { const u32 *a = (const u32 *)(iop_ram + (ret & 0x1FFFFF)); rt_trace("sddrv reply %d bytes: %08X %08X %08X %08X", outsz, a[0], a[1], a[2], a[3]); }
    rpc_end(w, CMD_RPC_CALL, pend[k & 63].serv, pend[k & 63].buff, pend[k & 63].buff);
}

/* one SIF command packet from the EE (word 2 = command id): set-up commands, "bind to a service" and "call a service" */
static void handle_cmd(u32 src, u32 size) {
    u32 w[32] = {0};
    for (u32 i = 0; i < size / 4 && i < 32; i++) w[i] = MR32(src + 4 * i);
    u32 cid = w[2];
    switch (cid) {
    case CMD_INIT_CMD:
        if (w[3] == 0) { ee_pktbuf = w[4]; if (rt_verbose) fprintf(stderr, "[iop] EE receive buffer %08X\n", ee_pktbuf); }
        else { u32 r[6] = { 0x18, 0, CMD_SET_SREG, 0, 0, 1 }; send_ee(r, 0x18); }   /* RPC ready: sreg[0] = 1 */
        return;
    case CMD_RPC_BIND: {
        u32 sid = w[8];
        if ((sid >> 16) == 0x0573) {            /* the sound driver's servers (iopcpu.c) */
            extern int rt_iopcpu_has_server(u32, u32 *); extern int rt_iopcpu_loaded(void);
            u32 buff;
            if (rt_iopcpu_loaded()) {
                if (!rt_iopcpu_has_server(sid, &buff)) { rpc_end(w, CMD_RPC_BIND, 0, 0, 0); return; }   /* not up yet: EE retries */
                Server *s = find_server(sid); s->buff = buff; s->name = "sddrv";
                rpc_end(w, CMD_RPC_BIND, 0x1000 + (u32)(s - servers) * 0x40, s->buff, s->buff);
                return;
            }
        }
        Server *s = find_server(sid);
        rpc_end(w, CMD_RPC_BIND, 0x1000 + (u32)(s - servers) * 0x40, s->buff, s->buff);
        return; }
    case CMD_RPC_CALL: {
        /* SifRpcCallPkt: hdr rec_id pkt_addr rpc_id client rpc_number send_size receive recv_size rmode server */
        int fno = w[8], insz = w[9], outsz = w[11];
        u32 recv = w[10], serv = w[13];
        Server *s = &servers[((serv - 0x1000) / 0x40) % 64];
        { extern void rt_iop_count(u32, int); rt_iop_count(s->sid, fno); }
        if (s->buff) { const u32 *a = (const u32 *)(iop_ram + (s->buff & 0x1FFFFF));
            rt_trace("rpc %08X/%d in %u: %08X %08X %08X %08X", s->sid, fno, insz, a[0], a[1], a[2], a[3]); }
        if (s->name && !strcmp(s->name, "sddrv")) {            /* run by the driver; answered in rt_iop_rpc_done */
            extern void rt_iopcpu_rpc(u32, u32, u32, int);
            int k = pend_n++ & 63; memcpy(pend[k].w, w, sizeof w); pend[k].serv = serv; pend[k].buff = s->buff;
            rt_iopcpu_rpc(s->sid, fno, insz, k);
            return;
        }
        static u8 out[0x40000];
        if (outsz > (int)sizeof out) outsz = sizeof out;
        int n = s->fn(s->sid, fno, iop_ram + (s->buff & 0x1FFFFF), insz, out, outsz);
        if (recv && n > 0) for (int i = 0; i < n; i++) MW8(recv + i, out[i]);
        rpc_end(w, CMD_RPC_CALL, serv, s->buff, s->buff);
        return; }
    case CMD_RESET_CMD:
        if (rt_verbose) fprintf(stderr, "[iop] IOP reset requested: %s\n", (char *)iop_ram + 0); /* nothing to reboot */
        return;
    }
    if (rt_verbose) { fprintf(stderr, "[iop] TODO sif command %08X:", cid); for (u32 i = 0; i < size / 4 && i < 16; i++) fprintf(stderr, " %08X", w[i]); fputc('\n', stderr); }
}

/* SifSetDma: copy each transfer into IOP memory; command packets (attr has the
 * interrupt bit 0x4 / go to the IOP command buffer) are then handled. */
u32 rt_sif_dma(u32 list, u32 count) {
    for (u32 i = 0; i < count; i++) {
        u32 src = MR32(list + 16*i), dst = MR32(list + 16*i + 4), sz = MR32(list + 16*i + 8), attr = MR32(list + 16*i + 12);
        rt_trace("sif dma %08X -> iop %08X size %X attr %X", src, dst, sz, attr);
        if (attr & 0x4) { handle_cmd(src, sz); continue; }
        for (u32 k = 0; k < sz; k++) iop_ram[(dst + k) & 0x1FFFFF] = MR8(src + k);
    }
    return 1;
}
/* SifSetReg / SifGetReg: register 4 always reads "IOP is up, sifcmd and sifrpc ready"; the others just store */
u32 rt_sif_reg(int set, u32 reg, u32 val) {
    static u32 sreg[64];
    if (set) { sreg[reg & 63] = val; return 0; }
    if ((reg & 0xFF) == 4) return 0x10000 | 0x20000 | 0x40000;   /* SMFLAG: IOP up, sifcmd + sifrpc ready */
    return sreg[reg & 63];
}

/* debug: RPC calls per server/function over the last 10 s, for the [state] log line */
static struct { u32 sid; int fno; u32 n; } rpc_cnt[64];
/* debug: count calls per service and function, printed by rt_iop_line in the 10-second [state] log lines */
void rt_iop_count(u32 sid, int fno) {
    for (int i = 0; i < 64; i++) {
        if (rpc_cnt[i].n && rpc_cnt[i].sid == sid && rpc_cnt[i].fno == fno) { rpc_cnt[i].n++; return; }
        if (!rpc_cnt[i].n) { rpc_cnt[i].sid = sid; rpc_cnt[i].fno = fno; rpc_cnt[i].n = 1; return; }
    }
}
/* (see rt_iop_count) */
void rt_iop_line(void) {
    fprintf(stderr, "[state] rpc calls (server/function x count):");
    for (int i = 0; i < 64 && rpc_cnt[i].n; i++) fprintf(stderr, " %08X/%d x%u", rpc_cnt[i].sid, rpc_cnt[i].fno, rpc_cnt[i].n);
    fputc('\n', stderr);
    memset(rpc_cnt, 0, sizeof rpc_cnt);
    { const char *e = RT_ENV("DDRX_DUMPEE");               /* debug: DDRX_DUMPEE=hexaddr:hexlen, EE memory in the log */
      if (e) { u32 a = (u32)strtoul(e, 0, 16), n = 0x40; const char *c = strchr(e, ':'); if (c) n = (u32)strtoul(c + 1, 0, 16);
        fprintf(stderr, "[state] EE %08X:", a);
        for (u32 i = 0; i < n / 4; i++) fprintf(stderr, "%s%08X", i % 8 ? " " : "\n   ", MR32(a + 4 * i));
        fputc('\n', stderr); } }
    if (RT_ENV("DDRX_SDSTAT")) {                         /* debug: the sound driver's status block in EE memory */
        fprintf(stderr, "[state] sddrv status @A2B680:");
        for (int i = 0; i < 64; i++) fprintf(stderr, "%s%08X", i % 8 ? " " : "\n   ", MR32(0xA2B680 + 4 * i));
        fputc('\n', stderr); }
}
