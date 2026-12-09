/* DDR X recomp runtime - GIF + GS (graphics synthesizer), software renderer.
 *
 * GIF: parses GIF tags (PACKED / REGLIST / IMAGE) from PATH1 (VU1 XGKICK),
 * PATH2 (VIF1 DIRECT) and PATH3 (GIF DMA) and writes GS registers.
 * GS: 4 MB local memory using the real PS2 page/block/column layouts, so data
 * written in one format and read in another (e.g. textures uploaded as 32-bit)
 * comes out right. Draws points, lines, triangles and sprites with texture/CLUT,
 * Gouraud colour, alpha blending, alpha/depth tests and scissor; nearest sampling.
 * The displayed frame buffer can be saved as a picture (DDRX_FRAMES=dir).
 *
 * Swizzle: 32-bit tables are the standard GS block/column order. 8-bit and 4-bit
 * pixels are placed through their relation to the 32-bit column layout (standard
 * formula used by PS2 texture tools). */
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include "plat.h"

extern int rt_verbose;
static u32 vram[1024 * 1024];                    /* 4 MB = 1M words */

/* ------------------------------------------------------------ memory layouts */
static const u8 blk32[4][8] = { {0,1,4,5,16,17,20,21},{2,3,6,7,18,19,22,23},{8,9,12,13,24,25,28,29},{10,11,14,15,26,27,30,31} };
static const u8 blkz32[4][8] = { {24,25,28,29,8,9,12,13},{26,27,30,31,10,11,14,15},{16,17,20,21,0,1,4,5},{18,19,22,23,2,3,6,7} };
static const u8 blk16[8][4] = { {0,2,8,10},{1,3,9,11},{4,6,12,14},{5,7,13,15},{16,18,24,26},{17,19,25,27},{20,22,28,30},{21,23,29,31} };
static const u8 blk16s[8][4] = { {0,2,16,18},{1,3,17,19},{8,10,24,26},{9,11,25,27},{4,6,20,22},{5,7,21,23},{12,14,28,30},{13,15,29,31} };
static const u8 col32[8][8] = { {0,1,4,5,8,9,12,13},{2,3,6,7,10,11,14,15},{16,17,20,21,24,25,28,29},{18,19,22,23,26,27,30,31},
                                {32,33,36,37,40,41,44,45},{34,35,38,39,42,43,46,47},{48,49,52,53,56,57,60,61},{50,51,54,55,58,59,62,63} };

/* word address of a 32-bit pixel */
static inline u32 addr32(u32 bp, u32 bw, u32 x, u32 y, int z) {
    u32 page = (y >> 5) * (bw ? bw : 1) + (x >> 6);
    u32 b = z ? blkz32[(y >> 3) & 3][(x >> 3) & 7] : blk32[(y >> 3) & 3][(x >> 3) & 7];
    return (bp * 64 + page * 2048 + b * 64 + col32[y & 7][x & 7]) & 0xFFFFF;
}
/* 16-bit: returns halfword index (word*2 + half) */
/* z = 1 for Z16/Z16S: depth formats use their own block order (block ^ 24, the same
 * relation as blkz32 to blk32; GS block tables for PSMZ16/PSMZ16S). */
static inline u32 addr16(u32 bp, u32 bw, u32 x, u32 y, int s, int z) {
    u32 page = (y >> 6) * (bw ? bw : 1) + (x >> 6);
    u32 b = s ? blk16s[(y >> 3) & 7][(x >> 4) & 3] : blk16[(y >> 3) & 7][(x >> 4) & 3];
    if (z) b ^= 24;
    u32 cx = x & 7, cy = y & 7, half = (x >> 3) & 1;
    return ((bp * 64 + page * 2048 + b * 64 + col32[cy][cx]) & 0xFFFFF) * 2 + half;
}
/* 8-bit: returns byte index */
static inline u32 addr8(u32 bp, u32 bw, u32 x, u32 y) {
    u32 bw2 = (bw ? bw : 2) >> 1; if (!bw2) bw2 = 1;
    u32 page = (y >> 6) * bw2 + (x >> 7);
    u32 b = blk32[(y >> 4) & 3][(x >> 4) & 7];
    u32 lx = x & 15, ly = y & 15;
    u32 swap = (((ly + 2) >> 2) & 1) * 4;
    u32 cy = ((((ly & ~3u) >> 1) + (ly & 1)) & 7), cx = (lx + swap) & 7;
    u32 byte = ((ly >> 1) & 1) + ((lx >> 2) & 2);
    return ((bp * 64 + page * 2048 + b * 64 + col32[cy][cx]) & 0xFFFFF) * 4 + byte;
}
/* 4-bit: returns nibble index */
static inline u32 addr4(u32 bp, u32 bw, u32 x, u32 y) {
    u32 bw2 = (bw ? bw : 2) >> 1; if (!bw2) bw2 = 1;
    u32 page = (y >> 7) * bw2 + (x >> 7);
    u32 b = blk16[(y >> 4) & 7][(x >> 5) & 3];
    u32 lx = x & 31, ly = y & 15;
    u32 swap = (((ly + 2) >> 2) & 1) * 4;
    u32 cy = ((((ly & ~3u) >> 1) + (ly & 1)) & 7), cx = (lx + swap) & 7;
    u32 nib = ((ly >> 1) & 1) + ((lx >> 3) & 3) * 2;
    return ((bp * 64 + page * 2048 + b * 64 + col32[cy][cx]) & 0xFFFFF) * 8 + nib;
}

enum { CT32 = 0, CT24 = 1, CT16 = 2, CT16S = 0x0A, T8 = 0x13, T4 = 0x14, T8H = 0x1B, T4HL = 0x24, T4HH = 0x2C,
       Z32 = 0x30, Z24 = 0x31, Z16 = 0x32, Z16S = 0x3A };

/* read one pixel of video memory: buffer start (in 256-word blocks), width (in 64 pixels), pixel format, x, y - through the GS's block / column layout */
static inline u32 rd(u32 bp, u32 bw, int psm, u32 x, u32 y) {
    switch (psm) {
    case CT32: case CT24: return vram[addr32(bp, bw, x, y, 0)];
    case Z32: case Z24: return vram[addr32(bp, bw, x, y, 1)];
    case CT16: case CT16S: case Z16: case Z16S: { u32 h = addr16(bp, bw, x, y, psm == CT16S || psm == Z16S, psm == Z16 || psm == Z16S); return ((u16 *)vram)[h]; }
    case T8: return ((u8 *)vram)[addr8(bp, bw, x, y)];
    case T4: { u32 n = addr4(bp, bw, x, y); return (((u8 *)vram)[n >> 1] >> ((n & 1) * 4)) & 15; }
    case T8H: return vram[addr32(bp, bw, x, y, 0)] >> 24;
    case T4HL: return (vram[addr32(bp, bw, x, y, 0)] >> 24) & 15;
    case T4HH: return vram[addr32(bp, bw, x, y, 0)] >> 28;
    }
    return 0;
}
/* write one pixel (mask = bits to leave alone) */
static inline void wr(u32 bp, u32 bw, int psm, u32 x, u32 y, u32 v, u32 mask) {
    switch (psm) {
    case CT32: case Z32: { u32 *p = &vram[addr32(bp, bw, x, y, psm == Z32)]; *p = (*p & mask) | (v & ~mask); return; }
    case CT24: case Z24: { u32 *p = &vram[addr32(bp, bw, x, y, psm == Z24)]; u32 m = mask | 0xFF000000; *p = (*p & m) | (v & ~m); return; }
    case CT16: case CT16S: case Z16: case Z16S: { u16 *p = &((u16 *)vram)[addr16(bp, bw, x, y, psm == CT16S || psm == Z16S, psm == Z16 || psm == Z16S)]; *p = (*p & (u16)mask) | (v & ~(u16)mask); return; }
    case T8: ((u8 *)vram)[addr8(bp, bw, x, y)] = v; return;
    case T4: { u32 n = addr4(bp, bw, x, y); u8 *p = &((u8 *)vram)[n >> 1]; if (n & 1) *p = (*p & 0x0F) | (v << 4); else *p = (*p & 0xF0) | (v & 15); return; }
    case T8H: { u32 *p = &vram[addr32(bp, bw, x, y, 0)]; *p = (*p & 0x00FFFFFF) | (v << 24); return; }
    case T4HL: { u32 *p = &vram[addr32(bp, bw, x, y, 0)]; *p = (*p & 0xF0FFFFFF) | ((v & 15) << 24); return; }
    case T4HH: { u32 *p = &vram[addr32(bp, bw, x, y, 0)]; *p = (*p & 0x0FFFFFFF) | ((v & 15) << 28); return; }
    }
}

/* 8 KB pages of video memory written by the CPU side (uploads, copies, read-backs):
 * the GPU renderer re-decodes textures that come from them */
static u32 page_gen[512];
static void gen_bump(u32 bp, u32 nblocks);
static void shadow_kill(u32 bp, u32 nblocks);
/* note that these pages of video memory changed, so textures decoded from them are decoded again */
static void gen_bump_(u32 bp, u32 nblocks) { for (u32 p = bp / 32; p <= (bp + nblocks) / 32 && p < bp / 32 + 512; p++) page_gen[p & 511]++; }
/* blocks (256 bytes) spanned by rows 0..y1 of a buffer */
static void gen_bump(u32 bp, u32 nblocks) { gen_bump_(bp, nblocks); shadow_kill(bp, nblocks); }
/* how many blocks of video memory a picture of that width, format and height covers */
static u32 rect_blocks(u32 bw, u32 psm, u32 y1) {
    u32 pw = 64, ph = 32;
    if ((psm & 0xF) == 2 || (psm & 0xF) == 0xA) ph = 64;
    else if (psm == T8) { pw = 128; ph = 64; }
    else if (psm == T4) { pw = 128; ph = 128; }
    u32 per = (bw * 64 + pw - 1) / pw; if (!per) per = 1;
    return per * ((y1 + ph - 1) / ph) * 32;
}
/* first block of the page row holding row y0 (with rect_blocks: the pages a transfer at
 * rows y0.. touches; the intro video writes 16x16 blocks all over a 448-row picture) */
static u32 rect_first_block(u32 bw, u32 psm, u32 y0) {
    u32 pw = 64, ph = 32;
    if ((psm & 0xF) == 2 || (psm & 0xF) == 0xA) ph = 64;
    else if (psm == T8) { pw = 128; ph = 64; }
    else if (psm == T4) { pw = 128; ph = 128; }
    u32 per = (bw * 64 + pw - 1) / pw; if (!per) per = 1;
    return per * (y0 / ph) * 32;
}
/* "upload shadows": the pixels of a recent whole-image upload, as sent (not swizzled), so
 * the GPU renderer can turn it into a texture without un-swizzling video memory. Dropped
 * as soon as anything else writes to its pages. */
typedef struct { int valid, filling; u32 bp, bw, psm, w, h, b0, b1; u32 *px; u64 hash; int hashed; } Shadow;   /* hash: fingerprint of px, worked out when first needed (gs_gl.h tex_get) */
/* 24 kept (was 8): a stage's first frames upload more than 8 pictures before drawing with
 * them, and the ones that had lost their copy were converted the slow way, out of video
 * memory - part of the "textures" stalls when a song screen comes up. */
#define NSHADOW 24
static Shadow shadows[NSHADOW]; static int shadow_next;
/* forget the 32-bit copies ("shadows") of uploads that overlap this stretch of video memory */
static void shadow_kill(u32 bp, u32 nblocks) {
    for (int i = 0; i < NSHADOW; i++) if (shadows[i].px && !shadows[i].filling && bp < shadows[i].b1 && shadows[i].b0 < bp + nblocks) shadows[i].valid = 0;
}
/* ---- "Video smoothing" (Tab menu, on by default; GPU renderer only)
 * The song and menu videos are small (320 pixels wide - measured: the game uploads each
 * video frame as 16x16-pixel tiles, x up to 304, into a 32-bit texture) and are stretched
 * over the whole screen. Drawn pixel-for-pixel like everything else they came out as big
 * squares, with the 8x8 block edges of their MPEG-2 compression on top. With this on:
 *  - the texture the tiles go into is noticed here (vid_note, from the uploads);
 *  - when it is turned into a GPU texture, the block edges are softened (vid_deblock);
 *  - when it is drawn, each screen pixel is worked out from the 16 video pixels around it
 *    (Catmull-Rom, in the shader) instead of copying the nearest one.
 * It can't add detail the video doesn't have. Nothing else is drawn differently. */
int rt_opt_vidsmooth = 1;
static int gs_frame;                                    /* frames shown so far (counted in rt_gs_vblank) */
static struct { u32 bp, bw; int w, h, tiles, last; } vid;   /* the texture video tiles are going into: place, size seen so far, tiles counted, frame of the last one */
/* an upload of one 16x16 32-bit tile at x, y (called from trx_start) */
static void vid_note(u32 bp, u32 bw, u32 x, u32 y) {
    if (vid.bp != bp || vid.bw != bw || gs_frame - vid.last > 30) { vid.bp = bp; vid.bw = bw; vid.w = vid.h = vid.tiles = 0; }   /* another place, or a new video after a pause */
    if ((int)x + 16 > vid.w) vid.w = (int)x + 16;
    if ((int)y + 16 > vid.h) vid.h = (int)y + 16;
    vid.tiles++; vid.last = gs_frame;
}
/* is the texture at bp / bw a video being played right now? (a whole frame's worth of tiles seen, the last within half a second) */
static int vid_is(u32 bp, u32 bw) {
    return rt_opt_vidsmooth && vid.tiles >= 64 && vid.bp == bp && vid.bw == bw && gs_frame - vid.last <= 30 && vid.w >= 64 && vid.h >= 64;
}
/* Soften the 8x8 block edges of a video frame (px: 32-bit pixels, stride of them per row,
 * the frame is w x h at the top left). At each block edge, when the step across it is small
 * (a compression seam, not a real outline: every colour within 24 of 255) and both sides are
 * flat next to it (within 10), the step is spread over the two pixels on each side. Real
 * edges and detail are left alone. The numbers are chosen by eye on a song video, not taken
 * from anywhere. */
static void vid_deblock(u32 *px, int stride, int w, int h) {
    for (int pass = 0; pass < 2; pass++) {                /* 0: edges between columns, 1: between rows */
        int step = pass ? stride : 1, n_edge = pass ? h : w, n_along = pass ? w : h, along = pass ? 1 : stride;
        for (int e = 8; e + 1 < n_edge; e += 8) for (int a = 0; a < n_along; a++) {
            u32 *q = px + (size_t)e * step + (size_t)a * along;
            u32 P1 = q[-2 * step], P0 = q[-step], Q0 = q[0], Q1 = q[step]; int ok = 1, d[3];
            for (int c = 0; c < 3 && ok; c++) {
                int p1 = (P1 >> (8 * c)) & 255, p0 = (P0 >> (8 * c)) & 255, q0 = (Q0 >> (8 * c)) & 255, q1 = (Q1 >> (8 * c)) & 255;
                d[c] = q0 - p0;
                if (abs(d[c]) > 24 || abs(p0 - p1) > 10 || abs(q0 - q1) > 10) ok = 0;
            }
            if (!ok || !(d[0] | d[1] | d[2])) continue;
            u32 nP1 = P1 & 0xFF000000u, nP0 = P0 & 0xFF000000u, nQ0 = Q0 & 0xFF000000u, nQ1 = Q1 & 0xFF000000u;
            for (int c = 0; c < 3; c++) {
                int p1 = (P1 >> (8 * c)) & 255, p0 = (P0 >> (8 * c)) & 255, q0 = (Q0 >> (8 * c)) & 255, q1 = (Q1 >> (8 * c)) & 255;
                int a8 = d[c] / 8, b8 = d[c] * 3 / 8;       /* p1 p0 | q0 q1 become an even slope */
                nP1 |= (u32)(p1 + a8) << (8 * c); nP0 |= (u32)(p0 + b8) << (8 * c);
                nQ0 |= (u32)(q0 - b8) << (8 * c); nQ1 |= (u32)(q1 - a8) << (8 * c);
            }
            q[-2 * step] = nP1; q[-step] = nP0; q[0] = nQ0; q[step] = nQ1;
        }
    }
}
static void gen_bump_(u32 bp, u32 nblocks);
static int hw_on;
static int null_render = -1;                      /* debug: DDRX_RENDERER=null draws nothing (timing tests) */
static void hw_sync_read(u32 bp, u32 nblocks);
static void hw_sync_write_before(u32 bp, u32 nblocks);

/* ------------------------------------------------------------ GS registers */
static u64 R[0x64];
static int primlog = -1;   /* DDRX_PRIMLOG=frame: log primitives from that frame on */
static int cur_path;                              /* GIF path of the data being processed (debug log) */
#define F(v, lo, n) ((u32)(((v) >> (lo)) & ((1ull << (n)) - 1)))
typedef struct { s32 x, y; u32 z; u32 rgba; float s, t, q; u32 u, v; u8 fog; } Vtx;
static Vtx vq[3]; static int nv;
static float curq = 1.0f;
static u32 clut[512];                          /* CLUT buffer, colours as 32-bit */
static u32 cbp0, cbp1;
static int frames_drawn;

/* a 16-bit colour to 32 bits; alpha comes from the TEXA register (one value for the top bit clear, one for set; optionally fully see-through for black) */
static u32 c16to32(u32 c, u64 texa, int alpha_exp) {
    u32 r = (c & 31) << 3, g = ((c >> 5) & 31) << 3, b = ((c >> 10) & 31) << 3;
    u32 a = (c & 0x8000) ? F(texa, 32, 8) : ((alpha_exp && !(c & 0x7FFF)) ? 0 : F(texa, 0, 8));
    return r | (g << 8) | (b << 16) | (a << 24);
}
/* load the colour table a TEX0 write asks for: 16 or 256 colours from video memory into "clut" (with the GS's reordering of 256-colour tables) */
static void clut_load(u64 tex0) {
    u32 cld = F(tex0, 61, 3), cbp = F(tex0, 37, 14), cpsm = F(tex0, 51, 4), csa = F(tex0, 56, 5), psm = F(tex0, 20, 6);
    int load = 0;
    switch (cld) { case 1: load = 1; break; case 2: load = 1; cbp0 = cbp; break; case 3: load = 1; cbp1 = cbp; break;
                   case 4: load = cbp != cbp0; cbp0 = cbp; break; case 5: load = cbp != cbp1; cbp1 = cbp; break; }
    if (!load) return;
    if (psm == T8 || psm == T8H || psm == T4 || psm == T4HL || psm == T4HH) hw_sync_read(cbp, 8);   /* a CLUT drawn on the GPU: read it back first */
    if (psm == T8 || psm == T8H) {
        for (u32 i = 0; i < 256; i++) {
            u32 x = (i & 7) | ((i & 0x10) >> 1), y = ((i & 8) >> 3) | ((i & 0xE0) >> 4);
            clut[i] = cpsm == CT32 ? rd(cbp, 1, CT32, x, y) : c16to32(rd(cbp, 1, cpsm == 2 ? CT16 : CT16S, x, y), R[0x3B], F(R[0x3B], 15, 1));
        }
    } else if (psm == T4 || psm == T4HL || psm == T4HH) {
        u32 base = (cpsm == CT32 ? (csa & 15) : csa) * 16;
        for (u32 i = 0; i < 16; i++)
            clut[(base + i) & 511] = cpsm == CT32 ? rd(cbp, 1, CT32, i & 7, i >> 3) : c16to32(rd(cbp, 1, cpsm == 2 ? CT16 : CT16S, i & 7, i >> 3), R[0x3B], F(R[0x3B], 15, 1));
    }
    extern u32 clut_hash_calc(void); clut_hash_calc();
}

/* ------------------------------------------------------------ per-primitive state
 * Everything the pixel loop needs is decoded once per primitive into DS (speed; the
 * rules are the same as reading the registers per pixel). */
typedef struct {
    int ctx; u32 prim;
    /* scissor */ s32 sx0, sx1, sy0, sy1;
    /* frame */ u32 fbp, fbw, fpsm, fbmsk;
    /* test */ int ate, atst, afail; u32 aref; int zte, ztst;
    /* zbuf */ u32 zbp, zpsm, zmsk;
    /* alpha */ int abe, A, B, C, D, pabe, colclamp, fba; u32 fix;
    /* texture */ int tme, fst, tfx, tcc; u32 tbp, tbw, tpsm, tw, th, wms, wmt, minu, maxu, minv, maxv, aem, ta0, ta1, cbase;
} DState;
static DState DS;
/* collect everything needed to draw a primitive from the registers of its drawing context: scissor, frame and depth buffer, tests, blending, texture */
static void prep(u32 prim, int ctx) {
    DState *d = &DS; d->ctx = ctx; d->prim = prim;
    u64 sc = R[0x40 + ctx], frame = R[0x4C + ctx], zbuf = R[0x4E + ctx], test = R[0x47 + ctx], alpha = R[0x42 + ctx];
    d->sx0 = F(sc, 0, 11); d->sx1 = F(sc, 16, 11); d->sy0 = F(sc, 32, 11); d->sy1 = F(sc, 48, 11);
    d->fbp = F(frame, 0, 9) * 32; d->fbw = F(frame, 16, 6); d->fpsm = F(frame, 24, 6); d->fbmsk = F(frame, 32, 32);
    d->ate = F(test, 0, 1); d->atst = F(test, 1, 3); d->aref = F(test, 4, 8); d->afail = F(test, 12, 2);
    d->zte = F(test, 16, 1); d->ztst = F(test, 17, 2);
    d->zbp = F(zbuf, 0, 9) * 32; d->zpsm = F(zbuf, 24, 4) | 0x30; d->zmsk = F(zbuf, 32, 1);
    d->abe = (prim >> 6) & 1; d->A = F(alpha, 0, 2); d->B = F(alpha, 2, 2); d->C = F(alpha, 4, 2); d->D = F(alpha, 6, 2); d->fix = F(alpha, 32, 8);
    d->pabe = F(R[0x49], 0, 1); d->colclamp = F(R[0x46], 0, 1); d->fba = F(R[0x4A + ctx], 0, 1);
    u64 tex0 = R[0x06 + ctx], clamp = R[0x08 + ctx], texa = R[0x3B];
    d->tme = (prim >> 4) & 1; d->fst = (prim >> 8) & 1;
    d->tfx = F(tex0, 35, 2); d->tcc = F(tex0, 34, 1);
    d->tbp = F(tex0, 0, 14); d->tbw = F(tex0, 14, 6); d->tpsm = F(tex0, 20, 6);
    d->tw = 1u << F(tex0, 26, 4); d->th = 1u << F(tex0, 30, 4);
    d->wms = F(clamp, 0, 2); d->wmt = F(clamp, 2, 2);
    d->minu = F(clamp, 4, 10); d->maxu = F(clamp, 14, 10); d->minv = F(clamp, 24, 10); d->maxv = F(clamp, 34, 10);
    d->aem = F(texa, 15, 1); d->ta0 = F(texa, 0, 8); d->ta1 = F(texa, 32, 8);
    { u32 cpsm = F(tex0, 51, 4), csa = F(tex0, 56, 5); d->cbase = (cpsm == CT32 ? (csa & 15) : csa) * 16; }
}

/* ------------------------------------------------------------ texture sampling */
static inline u32 tex_fetch(s32 u, s32 v) {
    const DState *d = &DS;
    switch (d->wms) { case 0: u &= d->tw - 1; break; case 1: u = u < 0 ? 0 : u >= (s32)d->tw ? (s32)d->tw - 1 : u; break;
                      case 2: u = u < (s32)d->minu ? (s32)d->minu : u > (s32)d->maxu ? (s32)d->maxu : u; break; case 3: u = (u & d->minu) | d->maxu; break; }
    switch (d->wmt) { case 0: v &= d->th - 1; break; case 1: v = v < 0 ? 0 : v >= (s32)d->th ? (s32)d->th - 1 : v; break;
                      case 2: v = v < (s32)d->minv ? (s32)d->minv : v > (s32)d->maxv ? (s32)d->maxv : v; break; case 3: v = (v & d->minv) | d->maxv; break; }
    u32 c = rd(d->tbp, d->tbw, d->tpsm, u, v);
    switch (d->tpsm) {
    case CT32: return c;
    case CT24: return (c & 0xFFFFFF) | ((d->aem && !(c & 0xFFFFFF)) ? 0 : d->ta0 << 24);
    case CT16: case CT16S: {
        u32 r = (c & 31) << 3, g = ((c >> 5) & 31) << 3, b = ((c >> 10) & 31) << 3;
        u32 a = (c & 0x8000) ? d->ta1 : ((d->aem && !(c & 0x7FFF)) ? 0 : d->ta0);
        return r | (g << 8) | (b << 16) | (a << 24); }
    case T8: case T8H: return clut[c & 255];
    case T4: case T4HL: case T4HH: return clut[(d->cbase + c) & 511];
    }
    return c;
}

/* ------------------------------------------------------------ pixel pipeline */
static long pixels_tried, pixels_written;
static int watch_x = -2, watch_y;
/* software renderer: one pixel through the scissor, alpha and depth tests, blending and the write masks */
static inline void put_pixel(s32 x, s32 y, u32 z, u32 c) {
    const DState *d = &DS;
    if (watch_x == -2) { const char *e = RT_ENV("DDRX_WATCHPX"); watch_x = -1; if (e) { watch_x = atoi(e); const char *q = strchr(e, ','); watch_y = q ? atoi(q + 1) : 0; } }
    if (watch_x >= 0 && (x == watch_x || x == watch_x + 1) && y == watch_y && primlog && gs_frame >= primlog - 1)
        fprintf(stderr, "[px] f%d (%d,%d) c %08X z %X fb %X tex %X ctx%d zte %d ztst %d zd %X ate %d atst %d aref %X fbmsk %X\n", gs_frame, x, y, c, z, d->fbp, d->tme ? d->tbp : 0xFFFF, d->ctx, d->zte, d->ztst, d->zte ? rd(d->zbp, d->fbw, d->zpsm, x, y) : 0, d->ate, d->atst, d->aref, d->fbmsk);
    pixels_tried++;
    if (x < d->sx0 || x > d->sx1 || y < d->sy0 || y > d->sy1) return;
    u32 fbmsk = d->fbmsk; int zwrite_off = 0;
    u32 a = c >> 24;
    /* alpha test */
    if (d->ate) {
        u32 ref = d->aref; int pass = 1;
        switch (d->atst) { case 0: pass = 0; break; case 1: pass = 1; break; case 2: pass = a < ref; break; case 3: pass = a <= ref; break;
                           case 4: pass = a == ref; break; case 5: pass = a >= ref; break; case 6: pass = a > ref; break; case 7: pass = a != ref; break; }
        if (!pass) {
            switch (d->afail) { case 0: return; case 1: zwrite_off = 1; break;   /* FB only */
                                case 2: fbmsk = 0xFFFFFFFF; break; case 3: fbmsk |= 0xFF000000; zwrite_off = 1; break; }
        }
    }
    /* depth test */
    if (d->zte) {
        u32 zd = rd(d->zbp, d->fbw, d->zpsm, x, y);
        if (d->zpsm == Z24) zd &= 0xFFFFFF;
        switch (d->ztst) { case 0: return; case 1: break; case 2: if (z < zd) return; break; case 3: if (z <= zd) return; break; }
        if (!d->zmsk && !zwrite_off) wr(d->zbp, d->fbw, d->zpsm, x, y, z, 0);
    }
    if (fbmsk == 0xFFFFFFFF) return;
    /* blending */
    u32 fpsm = d->fpsm;
    if (d->abe && (!d->pabe || (a & 0x80))) {
        u32 dd = rd(d->fbp, d->fbw, fpsm, x, y);
        if (fpsm == CT16 || fpsm == CT16S) dd = c16to32(dd, 0x8000000000ull, 0) | ((dd & 0x8000) ? 0x80000000 : 0);
        s32 cs[3] = { c & 255, (c >> 8) & 255, (c >> 16) & 255 }, cd[3] = { dd & 255, (dd >> 8) & 255, (dd >> 16) & 255 };
        s32 cc = d->C == 0 ? (s32)a : d->C == 1 ? (s32)(dd >> 24) : (s32)d->fix, out[3];
        for (int i = 0; i < 3; i++) {
            s32 va = d->A == 0 ? cs[i] : d->A == 1 ? cd[i] : 0, vb = d->B == 0 ? cs[i] : d->B == 1 ? cd[i] : 0, vd = d->D == 0 ? cs[i] : d->D == 1 ? cd[i] : 0;
            s32 r = (((va - vb) * cc) >> 7) + vd;
            out[i] = d->colclamp ? (r < 0 ? 0 : r > 255 ? 255 : r) : (r & 255);
        }
        c = out[0] | (out[1] << 8) | (out[2] << 16) | (c & 0xFF000000);
    }
    if (d->fba) c |= 0x80000000;    /* FBA */
    pixels_written++;
    if (fpsm == CT16 || fpsm == CT16S) {
        u32 c16 = ((c >> 3) & 31) | (((c >> 11) & 31) << 5) | (((c >> 19) & 31) << 10) | ((c >> 31) << 15);
        wr(d->fbp, d->fbw, fpsm, x, y, c16, fbmsk & 0xFFFF);
    } else wr(d->fbp, d->fbw, fpsm, x, y, c, fbmsk);
}

/* software renderer: the pixel's colour - the vertex colour, or the texture sample (nearest or bilinear, wrap modes) combined with it by the TEX0 function, plus fog */
static inline u32 shade(u32 col, float s, float t, float q, float uu, float vv) {
    const DState *d = &DS;
    if (!d->tme) return col;                                /* no texture */
    s32 u, v;
    if (d->fst) { u = (s32)(uu) >> 4; v = (s32)(vv) >> 4; }
    else { float iq = q ? 1.0f / q : 1.0f; u = (s32)floorf(s * iq * d->tw); v = (s32)floorf(t * iq * d->th); }
    u32 tc = tex_fetch(u, v);
    u32 tfx = d->tfx, tcc = d->tcc;
    s32 ct[4] = { tc & 255, (tc >> 8) & 255, (tc >> 16) & 255, tc >> 24 }, cf[4] = { col & 255, (col >> 8) & 255, (col >> 16) & 255, col >> 24 }, o[4];
    for (int i = 0; i < 3; i++) {
        s32 r;
        switch (tfx) { case 0: r = (ct[i] * cf[i]) >> 7; break; case 1: r = ct[i]; break; default: r = ((ct[i] * cf[i]) >> 7) + cf[3]; }
        o[i] = r > 255 ? 255 : r;
    }
    switch (tfx) { case 0: o[3] = tcc ? (ct[3] * cf[3]) >> 7 : cf[3]; break; case 1: o[3] = tcc ? ct[3] : cf[3]; break;
                   case 2: o[3] = tcc ? ct[3] + cf[3] : cf[3]; break; default: o[3] = tcc ? ct[3] : cf[3]; }
    if (o[3] > 255) o[3] = 255;
    return o[0] | (o[1] << 8) | (o[2] << 16) | ((u32)o[3] << 24);
}

/* ---- frame rate on screen, top left (PC options menu "Frame rate": On screen; DDRX_SHOWFPS=1).
 * Digits from a 3x5 pixel font, drawn as small boxes: the GPU renderer clears little
 * rectangles of the window (gs_gl.h, hw_present), the software renderer paints the picture. */
int rt_opt_fps_overlay = -1;                  /* 1 on, 0 off, -1 not set (then DDRX_SHOWFPS) */
static int fps_now = -1;                      /* frames the game drew in the last second (-1 = not known yet) */
static int fps_overlay_on(void) {
    if (rt_opt_fps_overlay >= 0) return rt_opt_fps_overlay;
    { static int e = -1; if (e < 0) { const char *v = getenv("DDRX_SHOWFPS"); e = v && *v == '1'; } return e; }
}
/* calls box(x, y, w, h, white) in units of one font pixel, from the top left; returns the width */
static int fps_boxes(void (*box)(void *, int, int, int, int, int), void *ctx) {
    static const unsigned short font[10] = { 0x7B6F, 0x2C97, 0x73E7, 0x73CF, 0x5BC9, 0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF };   /* 3x5, row by row, top bit first */
    char t[16]; snprintf(t, sizeof t, "%d", fps_now < 0 ? 0 : fps_now > 999 ? 999 : fps_now);
    int n = (int)strlen(t), w = n * 4 + 1;
    box(ctx, 0, 0, w, 7, 0);                                             /* dark backing so it reads on any picture */
    for (int i = 0; i < n; i++) { unsigned short g = font[t[i] - '0'];
        for (int y = 0; y < 5; y++) for (int x = 0; x < 3; x++) if (g & (1 << (14 - (y * 3 + x)))) box(ctx, 1 + i * 4 + x, 1 + y, 1, 1, 1); }
    return w;
}
/* ---- EARLY / LATE near the judgment (PC options menu; rt.c rt_br_el_judge says which).
 * 5x7 letters, 3 game pixels each, with a dark outline; placed in the game's 640x448
 * picture above the judgment word, centred on the player's lanes (the game's x offset). */
static void el_boxes(void (*box)(void *, int, int, int, int, u32), void *ctx) {
    static const unsigned char E_[7] = { 31, 16, 30, 16, 16, 16, 31 }, A_[7] = { 14, 17, 17, 31, 17, 17, 17 },
        R_[7] = { 30, 17, 17, 30, 20, 18, 17 }, L_[7] = { 16, 16, 16, 16, 16, 16, 31 }, Y_[7] = { 17, 17, 10, 4, 4, 4, 4 },
        T_[7] = { 31, 4, 4, 4, 4, 4, 4 };
    static const unsigned char *early[5] = { E_, A_, R_, L_, Y_ }, *late[4] = { L_, A_, T_, E_ };
    extern u64 rt_vblank_count;
    for (int p = 0; p < 2; p++) {
        if (!rt_el_kind[p] || rt_vblank_count >= rt_el_until[p]) continue;
        const unsigned char **w = rt_el_kind[p] == 1 ? early : late; int n = rt_el_kind[p] == 1 ? 5 : 4;
        u32 col = rt_el_kind[p] == 1 ? 0x40B0FF : 0xFF6040;           /* EARLY blue, LATE red (0xRRGGBB) */
        s32 side = (s32)MR32(0xA5A440u + 4 * p);                     /* the player's x offset from the middle (play screen setup 0x2F5B50): -176, 0 (centred / double) or +176 */
        if (side < -320 || side > 320) side = p ? 176 : -176;
        int u = 3, x0 = 320 + side - (n * 6 - 1) * u / 2, y0 = 132;
        for (int pass = 0; pass < 2; pass++)
            for (int i = 0; i < n; i++) for (int y = 0; y < 7; y++) for (int x = 0; x < 5; x++) if (w[i][y] & (16 >> x)) {
                int px = x0 + (i * 6 + x) * u, py = y0 + y * u;
                if (pass == 0) box(ctx, px - 1, py - 1, u + 2, u + 2, 0); else box(ctx, px, py, u, u, col);
            }
    }
}
/* ---- which song wheel (wheels.c), shown at the top for a few seconds after F2 / F3.
 * 5x7 capital letters, digits and - ( ) . : ; anything else is a gap. */
static const unsigned char *glyph5x7(char ch) {
    static const unsigned char L[26][7] = {
        {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11},{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E},{0x1E,0x11,0x11,0x11,0x11,0x11,0x1E},
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F},{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},{0x0E,0x11,0x10,0x17,0x11,0x11,0x0F},{0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
        {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E},{0x07,0x02,0x02,0x02,0x02,0x12,0x0C},{0x11,0x12,0x14,0x18,0x14,0x12,0x11},{0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
        {0x11,0x1B,0x15,0x15,0x11,0x11,0x11},{0x11,0x19,0x15,0x13,0x11,0x11,0x11},{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E},{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
        {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D},{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E},{0x1F,0x04,0x04,0x04,0x04,0x04,0x04},
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0E},{0x11,0x11,0x11,0x11,0x11,0x0A,0x04},{0x11,0x11,0x11,0x15,0x15,0x15,0x0A},{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
        {0x11,0x11,0x0A,0x04,0x04,0x04,0x04},{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F} };
    static const unsigned char D[10][7] = {
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},{0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},{0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},{0x06,0x08,0x10,0x1E,0x11,0x11,0x0E},{0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},{0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C} };
    static const unsigned char dash[7] = {0,0,0,0x1F,0,0,0}, lp[7] = {2,4,8,8,8,4,2}, rp[7] = {8,4,2,2,2,4,8}, dot[7] = {0,0,0,0,0,0x0C,0x0C}, col[7] = {0,0x0C,0x0C,0,0x0C,0x0C,0}, sl[7] = {1,1,2,4,8,0x10,0x10};
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
    if (ch >= 'A' && ch <= 'Z') return L[ch - 'A'];
    if (ch >= '0' && ch <= '9') return D[ch - '0'];
    return ch == '-' || ch == '_' ? dash : ch == '(' ? lp : ch == ')' ? rp : ch == '.' ? dot : ch == ':' ? col : ch == '/' ? sl : 0;
}
/* the "SONGS n/N: NAME" message after a song-wheel switch, drawn as boxes in a 5x7 dot font through "box" (so the same code serves both renderers) */
static void wheel_boxes(void (*box)(void *, int, int, int, int, u32), void *ctx) {
    extern u64 rt_vblank_count, rt_wheel_shown_until;
    extern int rt_wheel_pending(void), rt_wheel_active(void), rt_wheel_count(void);
    extern const char *rt_wheel_pending_name(void), *rt_wheel_name(void);
    extern const char *rt_wheel_note(void);
    const char *nt = rt_wheel_note();                    /* Find a song's note (a locked song) is shown in the same place */
    if (rt_vblank_count >= rt_wheel_shown_until && !nt) return;
    char t[96]; int p = rt_wheel_pending();
    if (nt) snprintf(t, sizeof t, "%s", nt);
    else snprintf(t, sizeof t, "SONGS %d/%d: %.60s", (p >= 0 ? p : rt_wheel_active()) + 1, rt_wheel_count(), p >= 0 ? rt_wheel_pending_name() : rt_wheel_name());
    int n = (int)strlen(t), u = 2; if (n > 52) n = 52;
    int w = (n * 6 + 3) * u, x0 = 320 - w / 2, y0 = 52;
    box(ctx, x0 - 4, y0 - 4, w + 8, 7 * u + 8, 0x101828);
    for (int i = 0; i < n; i++) { const unsigned char *g = glyph5x7(t[i]); if (!g) continue;
        for (int y = 0; y < 7; y++) for (int x = 0; x < 5; x++) if (g[y] & (16 >> x)) box(ctx, x0 + 2 * u + (i * 6 + x) * u, y0 + y * u, u, u, 0xFFE060); }
}
/* The phone test in a song (rt.c): the whole picture white for 6 frames (0.1 s, as the menu's
 * camera test), drawn over the game's own picture - so it reaches the screen with that frame,
 * through the same renderer, 120 fps pictures and all. */
u64 rt_cal_flash_until;                                  /* white while rt_vblank_count is below this */
int rt_cal_flash_on(void) { extern u64 rt_vblank_count; return rt_vblank_count < rt_cal_flash_until; }
static void cal_boxes(void (*box)(void *, int, int, int, int, u32), void *ctx) { box(ctx, 0, 0, 640, 448, 0xFFFFFF); }
/* ---- Timing breakdown after a song (rt.c has what it is and where the numbers come from).
 * One panel per player who played, at the bottom left of the game's 640x448 picture (under
 * the scores on the results screen, clear of its NEXT / EXIT line; two players: two narrower
 * panels side by side with shorter wording): a line of numbers, and a chart with
 * one dot per step hit - left to right through the song, above the middle line = early
 * (blue), below = late (red), the full height = 60 ms each way (further is drawn at the
 * edge). Drawn through "box" like the other messages, so both renderers show it. */
static void text_boxes(void (*box)(void *, int, int, int, int, u32), void *ctx, const char *t, int x0, int y0, int u, u32 col) {   /* a line of 5x7 dot letters, u game pixels per dot */
    for (int i = 0; t[i]; i++) { const unsigned char *g = glyph5x7(t[i]); if (!g) continue;
        for (int y = 0; y < 7; y++) for (int x = 0; x < 5; x++) if (g[y] & (16 >> x)) box(ctx, x0 + (i * 6 + x) * u, y0 + y * u, u, u, col); }
}
/* the timing-breakdown panels themselves (see above); nothing unless a song just ended */
static void stats_boxes(void (*box)(void *, int, int, int, int, u32), void *ctx) {
    extern u64 rt_vblank_count, rt_stats_until;
    extern int rt_stats_sum(int, double *, double *, int *, int *), rt_stats_step(int, int, float *, float *);
    if (rt_vblank_count >= rt_stats_until) return;
    int n[2], both; double avg[2], sd[2]; int e[2], l[2];
    for (int p = 0; p < 2; p++) n[p] = rt_stats_sum(p, &avg[p], &sd[p], &e[p], &l[p]);
    both = n[0] > 0 && n[1] > 0;
    for (int p = 0; p < 2; p++) {
        if (n[p] < 1) continue;
        int W = both ? 172 : 300, H = 66, x0 = both ? 10 + p * 178 : 20, y0 = 448 - H - 6;
        box(ctx, x0 - 1, y0 - 1, W + 2, H + 2, 0x606878); box(ctx, x0, y0, W, H, 0x101828);          /* frame, background */
        char t[64]; int a = (int)(fabs(avg[p]) + 0.5);
        if (both) snprintf(t, sizeof t, "P%d: %d MS %s", p + 1, a, a == 0 ? "(ON TIME)" : avg[p] < 0 ? "EARLY" : "LATE");
        else snprintf(t, sizeof t, "P%d TIMING: %d MS %s  SPREAD %d MS", p + 1, a, a == 0 ? "(ON TIME)" : avg[p] < 0 ? "EARLY" : "LATE", (int)(sd[p] + 0.5));
        text_boxes(box, ctx, t, x0 + 6, y0 + 4, 1, 0xFFE060);
        if (both) snprintf(t, sizeof t, "%d EARLY  %d LATE", e[p], l[p]);
        else snprintf(t, sizeof t, "%d STEPS: %d EARLY  %d LATE", n[p], e[p], l[p]);
        text_boxes(box, ctx, t, x0 + 6, y0 + 14, 1, 0xC0C8D8);
        int cx = x0 + 6, cw = W - 12, cy = y0 + 25, ch = 37, mid = cy + ch / 2;                         /* the chart */
        box(ctx, cx, cy, cw, ch, 0x000008); box(ctx, cx, mid, cw, 1, 0x505868);
        for (int i = 0; ; i++) { float ms, pos; if (!rt_stats_step(p, i, &ms, &pos)) break;
            if (pos < 0) pos = 0; if (pos > 1) pos = 1;
            float v = ms / 60.0f; if (v < -1) v = -1; if (v > 1) v = 1;
            int x = cx + (int)(pos * (cw - 2)), y = mid + (int)(v * (ch / 2 - 1));
            box(ctx, x, y, 2, 1, ms < -3.4f ? 0x40B0FF : ms > 3.4f ? 0xFF6040 : 0xFFFFFF); }         /* (white: within half a unit of dead on) */
    }
}
typedef struct { u32 *pic; int w, h; } SwElCtx;
static void sw_el_box(void *p, int x, int y, int w, int h, u32 col) {   /* game 640x448 -> picture pixels */
    SwElCtx *c = p;
    int x0 = x * c->w / 640, x1 = (x + w) * c->w / 640, y0 = y * c->h / 448, y1 = (y + h) * c->h / 448;
    u32 v = 0xFF000000 | ((col & 0xFF) << 16) | (col & 0xFF00) | ((col >> 16) & 0xFF);   /* picture is 0xAABBGGRR */
    for (int yy = y0; yy < y1 && yy < c->h; yy++) for (int xx = x0; xx < x1 && xx < c->w; xx++) if (xx >= 0 && yy >= 0) c->pic[yy * c->w + xx] = v;
}
typedef struct { u32 *pic; int w, h, u; } SwBoxCtx;
/* a filled box in the software renderer's finished picture (for the FPS / EARLY-LATE / wheel messages) */
static void sw_box(void *p, int x, int y, int w, int h, int white) {
    SwBoxCtx *c = p;
    for (int yy = y * c->u; yy < (y + h) * c->u && yy < c->h; yy++) for (int xx = x * c->u; xx < (x + w) * c->u && xx < c->w; xx++)
        c->pic[yy * c->w + xx] = white ? 0xFFFFFFFF : 0xFF000000;
}
static u32 tab32[32][64]; static u32 tab8[64][128]; static u32 tab4[128][128]; static int tabs_ready;   /* in-page offsets (words / bytes / nibbles) */
/* fill the in-page address tables (once): where pixel x, y of a page sits, per format */
static void tabs_init(void) {
    if (tabs_ready) return;
    tabs_ready = 1;
    for (u32 y = 0; y < 32; y++) for (u32 x = 0; x < 64; x++) tab32[y][x] = addr32(0, 1, x, y, 0);
    for (u32 y = 0; y < 64; y++) for (u32 x = 0; x < 128; x++) tab8[y][x] = addr8(0, 2, x, y);
    for (u32 y = 0; y < 128; y++) for (u32 x = 0; x < 128; x++) tab4[y][x] = addr4(0, 2, x, y);
}
#include "gs_gl.h"
/* a hash of the colour table (texture cache key in the GPU renderer) */
u32 clut_hash_calc(void) { u32 h = 2166136261u; for (int i = 0; i < 512; i++) h = (h ^ clut[i]) * 16777619u; clut_hash = h; return h; }

/* draw a sprite (an upright rectangle from two corners) */
static void draw_sprite(u32 prim, int ctx, Vtx *a, Vtx *b) {
    if (null_render) return;
    prep(prim, ctx);
    if (hw_on) { hw_sprite(a, b); return; }
    u64 ofs = R[0x18 + ctx];
    s32 ox = F(ofs, 0, 16), oy = F(ofs, 32, 16);
    s32 x0 = (a->x - ox), y0 = (a->y - oy), x1 = (b->x - ox), y1 = (b->y - oy);
    float u0 = a->u, v0 = a->v, u1 = b->u, v1 = b->v, s0 = a->s, t0 = a->t, s1 = b->s, t1 = b->t;
    if (x0 > x1) { s32 t = x0; x0 = x1; x1 = t; float f = u0; u0 = u1; u1 = f; f = s0; s0 = s1; s1 = f; }
    if (y0 > y1) { s32 t = y0; y0 = y1; y1 = t; float f = v0; v0 = v1; v1 = f; f = t0; t0 = t1; t1 = f; }
    s32 px0 = (x0 + 15) >> 4, px1 = (x1 + 15) >> 4, py0 = (y0 + 15) >> 4, py1 = (y1 + 15) >> 4;
    /* only walk pixels inside the scissor box */
    if (px0 < DS.sx0) px0 = DS.sx0; if (px1 > DS.sx1 + 1) px1 = DS.sx1 + 1;
    if (py0 < DS.sy0) py0 = DS.sy0; if (py1 > DS.sy1 + 1) py1 = DS.sy1 + 1;
    if (primlog < 0) { const char *e = RT_ENV("DDRX_PRIMLOG"); primlog = e ? atoi(e) + 1 : 0; }
    if (primlog && gs_frame >= primlog - 1) { static int k; if (k++ < 3000) fprintf(stderr, "[prim] f%d frame %llX test %llX alpha %llX fba %llX | sprite ctx%d (%d,%d)-(%d,%d) rgba %08X prim %03X tex0 %016llX uv %g,%g-%g,%g\n", gs_frame, (unsigned long long)R[0x4C + ctx], (unsigned long long)R[0x47 + ctx], (unsigned long long)R[0x42 + ctx], (unsigned long long)R[0x4A + ctx], ctx, px0, py0, px1, py1, b->rgba, prim, (unsigned long long)R[0x06 + ctx], u0, v0, u1, v1); }
    float dx = x1 - x0 ? (float)(x1 - x0) : 1, dy = y1 - y0 ? (float)(y1 - y0) : 1;
    float q1 = b->q;
    for (s32 y = py0; y < py1; y++) {
        float fy = ((y << 4) - y0) / dy, t = t0 + (t1 - t0) * fy, vv = v0 + (v1 - v0) * fy;
        for (s32 x = px0; x < px1; x++) {
            float fx = ((x << 4) - x0) / dx;
            put_pixel(x, y, b->z, shade(b->rgba, s0 + (s1 - s0) * fx, t, q1, u0 + (u1 - u0) * fx, vv));
        }
    }
}
/* software renderer: one triangle */
static void draw_tri(u32 prim, int ctx, Vtx *v0, Vtx *v1, Vtx *v2) {
    /* Edge functions in the GS's 12.4 fixed point, sampled at pixel positions, with a
     * top-left fill rule so pixels on an edge shared by two triangles are drawn once
     * (otherwise blended quads show a bright seam). Stepped along each row. */
    if (null_render) return;
    prep(prim, ctx);
    if (hw_on) { hw_tri(v0, v1, v2); return; }
    u64 ofs = R[0x18 + ctx];
    s32 ox = F(ofs, 0, 16), oy = F(ofs, 32, 16);
    s64 X[3] = { (s32)v0->x - ox, (s32)v1->x - ox, (s32)v2->x - ox };
    s64 Y[3] = { (s32)v0->y - oy, (s32)v1->y - oy, (s32)v2->y - oy };
    Vtx *V[3] = { v0, v1, v2 };
    s64 area = (X[1] - X[0]) * (Y[2] - Y[0]) - (X[2] - X[0]) * (Y[1] - Y[0]);
    if (area == 0) return;
    if (area < 0) { s64 t = X[1]; X[1] = X[2]; X[2] = t; t = Y[1]; Y[1] = Y[2]; Y[2] = t; Vtx *tv = V[1]; V[1] = V[2]; V[2] = tv; area = -area; }
    s64 minx = X[0] < X[1] ? (X[0] < X[2] ? X[0] : X[2]) : (X[1] < X[2] ? X[1] : X[2]);
    s64 maxx = X[0] > X[1] ? (X[0] > X[2] ? X[0] : X[2]) : (X[1] > X[2] ? X[1] : X[2]);
    s64 miny = Y[0] < Y[1] ? (Y[0] < Y[2] ? Y[0] : Y[2]) : (Y[1] < Y[2] ? Y[1] : Y[2]);
    s64 maxy = Y[0] > Y[1] ? (Y[0] > Y[2] ? Y[0] : Y[2]) : (Y[1] > Y[2] ? Y[1] : Y[2]);
    s32 px0 = (s32)((minx + 15) >> 4), px1 = (s32)((maxx + 15) >> 4), py0 = (s32)((miny + 15) >> 4), py1 = (s32)((maxy + 15) >> 4);
    if (px0 < DS.sx0) px0 = DS.sx0; if (px1 > DS.sx1 + 1) px1 = DS.sx1 + 1;
    if (py0 < DS.sy0) py0 = DS.sy0; if (py1 > DS.sy1 + 1) py1 = DS.sy1 + 1;
    if (px0 >= px1 || py0 >= py1) return;
    if (primlog < 0) { const char *e = RT_ENV("DDRX_PRIMLOG"); primlog = e ? atoi(e) + 1 : 0; }
    if (primlog && gs_frame >= primlog - 1) { static int k; if (k++ < 3000) fprintf(stderr, "[prim] p%d f%d frame %llX zbuf %llX test %llX alpha %llX | ", cur_path, gs_frame, (unsigned long long)R[0x4C + ctx], (unsigned long long)R[0x4E + ctx], (unsigned long long)R[0x47 + ctx], (unsigned long long)R[0x42 + ctx]); if (k < 3000) fprintf(stderr, "tri ctx%d (%d,%d)-(%d,%d) rgba %08X prim %03X tex0 %016llX\n", ctx, px0, py0, px1, py1, V[2]->rgba, prim, (unsigned long long)R[0x06 + ctx]); }
    /* edge i goes from vertex (i+1)%3 to (i+2)%3; bias excludes non-top-left edges */
    s64 bias[3], EX[3], EY[3];
    for (int i = 0; i < 3; i++) {
        int a = (i + 1) % 3, b = (i + 2) % 3;
        s64 dy = Y[b] - Y[a], dx = X[b] - X[a];
        int topleft = (dy < 0) || (dy == 0 && dx > 0);
        bias[i] = topleft ? 0 : -1;
        EX[i] = -dy * 16;                     /* change of e[i] for x + 1 pixel */
        EY[i] = dx;
    }
    int gour = (prim >> 3) & 1;
    float inv = 1.0f / (float)area;
    int zflat = V[0]->z == V[1]->z && V[1]->z == V[2]->z;
    for (s32 y = py0; y < py1; y++) {
        s64 sx = (s64)px0 << 4, sy = (s64)y << 4, e[3];
        for (int i = 0; i < 3; i++) { int a = (i + 1) % 3; e[i] = EY[i] * (sy - Y[a]) + (EX[i] / 16) * (sx - X[a]); }
        for (s32 x = px0; x < px1; x++, e[0] += EX[0], e[1] += EX[1], e[2] += EX[2]) {
            if (e[0] + bias[0] < 0 || e[1] + bias[1] < 0 || e[2] + bias[2] < 0) continue;
            float W[3] = { e[0] * inv, e[1] * inv, e[2] * inv };
            u32 col;
            if (gour) {
                float c[4] = {0};
                for (int k = 0; k < 3; k++) for (int i = 0; i < 4; i++) c[i] += W[k] * ((V[k]->rgba >> (i * 8)) & 255);
                for (int i = 0; i < 4; i++) { c[i] += 0.5f; if (c[i] > 255) c[i] = 255; }
                col = (u32)c[0] | ((u32)c[1] << 8) | ((u32)c[2] << 16) | ((u32)c[3] << 24);
            } else col = v2->rgba;
            float s = 0, t = 0, q = 0, u = 0, v = 0;
            if (DS.tme) for (int k = 0; k < 3; k++) { s += W[k] * V[k]->s; t += W[k] * V[k]->t; q += W[k] * V[k]->q; u += W[k] * V[k]->u; v += W[k] * V[k]->v; }
            /* depth: exact when the triangle is flat (the usual 2D layer case); otherwise
             * interpolated in double and rounded. Float truncation turned FDFF into FDFE on
             * some pixels, which then failed a GEQUAL depth test: the dotted lines on the
             * title screen. */
            u32 zz;
            if (zflat) zz = V[0]->z;
            else { double dz = 0; for (int k = 0; k < 3; k++) dz += (double)e[k] / (double)area * (double)V[k]->z; zz = dz <= 0 ? 0 : dz >= 4294967295.0 ? 0xFFFFFFFFu : (u32)(dz + 0.5); }
            put_pixel(x, y, zz, shade(col, s, t, q, u, v));
        }
    }
}
/* draw a line */
static void draw_line(u32 prim, int ctx, Vtx *a, Vtx *b) {
    prep(prim, ctx);
    if (hw_on) { hw_line(a, b); return; }
    u64 ofs = R[0x18 + ctx];
    s32 ox = F(ofs, 0, 16), oy = F(ofs, 32, 16);
    float x0 = (a->x - ox) / 16.0f, y0 = (a->y - oy) / 16.0f, x1 = (b->x - ox) / 16.0f, y1 = (b->y - oy) / 16.0f;
    int n = (int)fmaxf(fabsf(x1 - x0), fabsf(y1 - y0)) + 1;
    if (n > 4096) return;
    for (int i = 0; i < n; i++) { float f = n > 1 ? (float)i / (n - 1) : 0; put_pixel((s32)(x0 + (x1 - x0) * f), (s32)(y0 + (y1 - y0) * f), b->z, shade(b->rgba, a->s, a->t, a->q, a->u, a->v)); }
}

/* a vertex arrived (XYZ2 / XYZF2 write): add it to the queue and, when the primitive type has enough, draw (points, lines, triangles, strips, fans, sprites) */
static void vertex(Vtx v, int kick) {
    u32 prim = F(R[0x00], 0, 11), type = prim & 7;
    u32 attr = F(R[0x1A], 0, 1) ? prim : ((prim & 7) | (F(R[0x1B], 3, 8) << 3));
    int ctx = (attr >> 9) & 1;
    static const int need[8] = { 1, 2, 2, 3, 3, 3, 2, 1 };
    vq[nv++] = v;
    if (nv < need[type]) return;
    if (kick) {
        switch (type) {
        case 0: draw_line(attr, ctx, &vq[0], &vq[0]); break;
        case 1: case 2: draw_line(attr, ctx, &vq[0], &vq[1]); break;
        case 3: case 4: case 5: draw_tri(attr, ctx, &vq[0], &vq[1], &vq[2]); break;
        case 6: draw_sprite(attr, ctx, &vq[0], &vq[1]); break;
        }
        frames_drawn++;
    }
    switch (type) {
    case 0: case 1: case 3: case 6: nv = 0; break;
    case 2: vq[0] = vq[1]; nv = 1; break;
    case 4: vq[0] = vq[1]; vq[1] = vq[2]; nv = 2; break;
    case 5: vq[1] = vq[2]; nv = 2; break;
    }
}

/* ------------------------------------------------------------ image transfers */
static u32 trx_x, trx_y; static int trx_active; static u32 trx_got, trx_extra;
static Shadow *cur_shadow;
/* TRXDIR written: an image transfer starts (upload from the game, or a copy inside video memory, done here at once) */
static void trx_start(void) {
    if (RT_ENV("DDRX_REGLOG") && primlog > 0 && gs_frame >= primlog - 1) { static int k; if (k++ < 400) fprintf(stderr, "[trxsum] path%d previous transfer got %u bytes (%u after it ended); new %016llX %016llX dir %u\n", cur_path, trx_got, trx_extra, (unsigned long long)R[0x50], (unsigned long long)R[0x52], (u32)F(R[0x53], 0, 2)); }
    trx_got = trx_extra = 0;
    trx_x = 0; trx_y = 0;
    if (cur_shadow) { cur_shadow->filling = 0; cur_shadow->valid = 0; cur_shadow = 0; }
    u32 dir = F(R[0x53], 0, 2);
    trx_active = dir == 0;
    if (dir == 0) {                                         /* host -> local: GPU copies of that memory go stale */
        u64 bb = R[0x50], pos = R[0x51], reg = R[0x52];
        u32 dbp = F(bb, 32, 14), dbw = F(bb, 48, 6), dpsm = F(bb, 56, 6), n = rect_blocks(dbw, dpsm, F(pos, 48, 11) + F(reg, 32, 12));
        u32 b0 = rect_first_block(dbw, dpsm, F(pos, 48, 11)); if (b0 >= n) b0 = 0;
        hw_sync_write_before(dbp + b0, n - b0); gen_bump(dbp + b0, n - b0);   /* only the page rows written */
        u32 w = F(reg, 0, 12), h = F(reg, 32, 12);
        if (dpsm == CT32 && w == 16 && h == 16) vid_note(dbp, dbw, F(pos, 32, 11), F(pos, 48, 11));   /* (video smoothing: a video tile?) */
        if (hw_on && F(pos, 32, 11) == 0 && F(pos, 48, 11) == 0 && w * h >= 4096 && w * h <= 1024 * 1024 && (dpsm == T8 || dpsm == CT32 || dpsm == T4)) {
            Shadow *sh = &shadows[shadow_next++ % NSHADOW];
            for (int i = 0; i < NSHADOW; i++) if (shadows[i].bp == dbp && shadows[i].px) { sh = &shadows[i]; break; }   /* same place: reuse */
            sh->px = realloc(sh->px, (size_t)w * h * 4);
            sh->valid = 0; sh->filling = 1; sh->hashed = 0; sh->bp = dbp; sh->bw = dbw; sh->psm = dpsm; sh->w = w; sh->h = h; sh->b0 = dbp; sh->b1 = dbp + n;
            cur_shadow = sh;
        } else cur_shadow = 0;
    }
    if (dir == 2) {                                         /* local -> local copy */
        u64 bb = R[0x50], pos = R[0x51], reg = R[0x52];
        u32 sbp = F(bb, 0, 14), sbw = F(bb, 16, 6), spsm = F(bb, 24, 6), dbp = F(bb, 32, 14), dbw = F(bb, 48, 6), dpsm = F(bb, 56, 6);
        u32 sx = F(pos, 0, 11), sy = F(pos, 16, 11), dx = F(pos, 32, 11), dy = F(pos, 48, 11), w = F(reg, 0, 12), h = F(reg, 32, 12);
        hw_sync_read(sbp, rect_blocks(sbw, spsm, sy + h));
        hw_sync_write_before(dbp, rect_blocks(dbw, dpsm, dy + h)); gen_bump(dbp, rect_blocks(dbw, dpsm, dy + h));
        for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) wr(dbp, dbw, dpsm, dx + x, dy + y, rd(sbp, sbw, spsm, sx + x, sy + y), 0);
    }
}
/* picture data for an upload to video memory (after BITBLTBUF / TRXPOS / TRXREG / TRXDIR): write the pixels and keep a 32-bit shadow copy for the texture cache */
static void trx_data(const u8 *p, u32 nbytes) {
    trx_got += nbytes; if (!trx_active) trx_extra += nbytes;
    if (!trx_active) return;
    u64 bb = R[0x50], pos = R[0x51], reg = R[0x52];
    u32 dbp = F(bb, 32, 14), dbw = F(bb, 48, 6), dpsm = F(bb, 56, 6);
    u32 dx = F(pos, 32, 11), dy = F(pos, 48, 11), w = F(reg, 0, 12), h = F(reg, 32, 12);
    if (!w || !h) return;
    tabs_init();
    /* (CT32 with a buffer width of 0: the tables' page sum would differ from addr32, which
     * counts it as 1 - such an upload takes the slow, exact way) */
    int fast_ok = ((dpsm == CT32 && dbw >= 1) || ((dpsm == T8 || dpsm == T4) && dbw >= 2 && !(dbw & 1)));
    if (RT_ENV("DDRX_TRXSTAT") && trx_x == 0 && trx_y == 0) { static int k; if (k++ < 400) fprintf(stderr, "[trx] psm %02X bw %u %ux%u at %u,%u bytes %u fast %d\n", dpsm, dbw, w, h, dx, dy, nbytes, fast_ok); }   /* debug */
    u32 bits = dpsm == CT32 || dpsm == Z32 ? 32 : dpsm == CT24 || dpsm == Z24 ? 24 : (dpsm & 0xF) == 2 || (dpsm & 0xF) == 0xA ? 16 : dpsm == T8 || dpsm == T8H ? 8 : 4;
    u32 npix = nbytes * 8 / bits;
    for (u32 i = 0; i < npix && trx_y < h; i++) {
        /* fast path: whole rows of CT32 / T8 pixels, addresses from per-page tables */
        if (fast_ok && trx_x == 0 && npix - i >= w && bits == 4 && !(i & 1)) {   /* 16-colour rows, fast path */
            u32 y = dy + trx_y; u8 *b = (u8 *)vram; const u32 *rt4 = tab4[y & 127];
            u32 prow = (y >> 7) * (dbw >> 1), *sp = cur_shadow ? cur_shadow->px + trx_y * w : 0;
            for (u32 x = 0; x < w; x++) {
                u32 X = dx + x, v = (p[(i + x) >> 1] >> (((i + x) & 1) * 4)) & 15;
                u32 nib = (((dbp + (prow + (X >> 7)) * 32) * 512 + rt4[X & 127]) & 0x7FFFFF);
                u8 *q = &b[nib >> 1]; u32 sh = (nib & 1) * 4;
                *q = (u8)((*q & ~(15u << sh)) | (v << sh));
                if (sp) sp[x] = v;
            }
            i += w - 1; trx_y++;
            continue;
        }
        if (fast_ok && trx_x == 0 && npix - i >= w && (bits == 32 || bits == 8)) {
            u32 y = dy + trx_y;
            if (bits == 32) {
                for (u32 x = 0; x < w; x++) {
                    u32 X = dx + x, page = (y >> 5) * dbw + (X >> 6), v;
                    memcpy(&v, p + (i + x) * 4, 4);
                    vram[((dbp + page * 32) * 64 + tab32[y & 31][X & 63]) & 0xFFFFF] = v;
                    if (cur_shadow) cur_shadow->px[trx_y * w + x] = v;
                }
            } else {
                u8 *b = (u8 *)vram; const u32 *rt8 = tab8[y & 63];
                u32 prow = (y >> 6) * (dbw >> 1), *sp = cur_shadow ? cur_shadow->px + trx_y * w : 0;
                const u8 *src = p + i;
                for (u32 x = 0; x < w; x++) {
                    u32 X = dx + x, v = src[x];
                    b[((dbp + (prow + (X >> 7)) * 32) * 256 + rt8[X & 127]) & 0x3FFFFF] = (u8)v;
                    if (sp) sp[x] = v;
                }
            }
            i += w - 1; trx_y++;
            continue;
        }
        u32 v;
        switch (bits) { case 32: memcpy(&v, p + i * 4, 4); break; case 24: v = p[i*3] | (p[i*3+1] << 8) | (p[i*3+2] << 16); break;
                        case 16: { u16 h16; memcpy(&h16, p + i * 2, 2); v = h16; break; } case 8: v = p[i]; break; default: v = (p[i >> 1] >> ((i & 1) * 4)) & 15; }
        if (fast_ok && bits != 4) {                          /* table addresses (same result as wr) */
            u32 X = dx + trx_x, Y = dy + trx_y;
            if (bits == 32) vram[((dbp + ((Y >> 5) * dbw + (X >> 6)) * 32) * 64 + tab32[Y & 31][X & 63]) & 0xFFFFF] = v;
            else ((u8 *)vram)[((dbp + ((Y >> 6) * (dbw >> 1) + (X >> 7)) * 32) * 256 + tab8[Y & 63][X & 127]) & 0x3FFFFF] = (u8)v;
        } else wr(dbp, dbw, dpsm, dx + trx_x, dy + trx_y, v, 0);
        if (cur_shadow) cur_shadow->px[trx_y * w + trx_x] = v;
        if (++trx_x >= w) { trx_x = 0; trx_y++; }
    }
    if (trx_y >= h) {
        trx_active = 0;
        if (cur_shadow) { cur_shadow->filling = 0; cur_shadow->valid = 1; cur_shadow = 0; }
        const char *dd = RT_ENV("DDRX_TRXDUMP");          /* debug: save each finished upload (raw values) */
        if (dd && primlog > 0 && gs_frame >= primlog - 1 && w * h > 4096) {
            static int k; char path[512]; snprintf(path, sizeof path, "%s/trx_%04d_%04X_%ux%u.pgm", dd, k++, dbp, w, h);
            FILE *f = fopen(path, "wb"); if (f) { fprintf(f, "P5 %u %u 255\n", w, h);
                for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) fputc(rd(dbp, dbw, dpsm, dx + x, dy + y) & 255, f); fclose(f); }
        }
    }
}

/* ------------------------------------------------------------ register writes */
static void reg_write(u32 r, u64 v) {
    r &= 0x7F;
    { static int lim = -1; if (lim < 0) lim = RT_ENV("DDRX_GSLOG") ? atoi(RT_ENV("DDRX_GSLOG")) : 0;
      if (lim > 0) { lim--; fprintf(stderr, "[gsreg] %02X = %016llX\n", r, (unsigned long long)v); } }
    static int reglog = -1; if (reglog < 0) reglog = RT_ENV("DDRX_REGLOG") != 0;
    if (reglog && primlog > 0 && gs_frame >= primlog - 1) { static int k; if (k++ < 4000) fprintf(stderr, "[reg] %02X = %016llX\n", r, (unsigned long long)v); }
    if (primlog > 0 && gs_frame >= primlog - 1 && r >= 0x50 && r <= 0x53) { static int k; if (k++ < 400) fprintf(stderr, "[trx] %02X = %016llX\n", r, (unsigned long long)v); }
    if (r < 0x64) R[r] = v;
    Vtx x;
    switch (r) {
    case 0x00: nv = 0; break;                                                   /* PRIM */
    case 0x01: curq = 1.0f; break;
    case 0x02: { u32 q = (u32)(v >> 0); (void)q; break; }
    case 0x04: case 0x0C: case 0x05: case 0x0D: {                               /* XYZF2/XYZF3/XYZ2/XYZ3 */
        memset(&x, 0, sizeof x);
        x.x = F(v, 0, 16); x.y = F(v, 16, 16);
        x.z = (r == 0x04 || r == 0x0C) ? F(v, 32, 24) : F(v, 32, 32);
        x.rgba = (u32)R[0x01];
        float fq; u32 qb = (u32)(R[0x01] >> 32); memcpy(&fq, &qb, 4); x.q = fq ? fq : 1.0f;
        u32 sb = (u32)R[0x02], tb = (u32)(R[0x02] >> 32); memcpy(&x.s, &sb, 4); memcpy(&x.t, &tb, 4);
        x.u = F(R[0x03], 0, 14); x.v = F(R[0x03], 16, 14);
        vertex(x, r == 0x04 || r == 0x05);
        break; }
    case 0x06: case 0x07: clut_load(v); break;                                  /* TEX0 */
    case 0x53: trx_start(); break;                                              /* TRXDIR */
    case 0x54: trx_data((const u8 *)&v, 8); break;                              /* HWREG */
    case 0x60: { extern void rt_gs_signal(u32, u32); rt_gs_signal((u32)v, (u32)(v >> 32)); break; }  /* SIGNAL */
    case 0x61: { extern void rt_gs_finish(void); rt_gs_finish(); break; }                           /* FINISH */
    case 0x62: { extern void rt_gs_label(u32, u32); rt_gs_label((u32)v, (u32)(v >> 32)); break; }    /* LABEL */
    }
}

/* ------------------------------------------------------------ GIF */
typedef struct { u32 nloop, flg, nreg, regs[16], ri, eop, active; u64 tag1; } GifState;
static GifState gif[4];

static void gif_qwords_(const u32 *q, u32 nq, int path);
/* Test tool: DDRX_GIFREC=file:firstframe:frames saves everything sent to the GS (plus video
 * memory at the start) so test runs can replay and profile the drawing code alone
 * (DDRX_GIFPLAY=file). Off by default. */
static FILE *gifrec; static int gifrec_from, gifrec_n, gifrec_on;
/* test / F12 capture: write everything sent to the GS for a number of frames to a file that can be replayed later (DDRX_GIFREC, DDRX_GIFPLAY); the capture holds game art, so it stays on the player's PC */
static void gifrec_frame(int n) {
    static int init; if (!init) { init = 1; const char *e = RT_ENV("DDRX_GIFREC");
        char fn[256]; if (e && sscanf(e, "%255[^:]:%d:%d", fn, &gifrec_from, &gifrec_n) == 3) gifrec = fopen(fn, "wb"); }
    if (plat_capture_req && !gifrec) {
        /* F12: save what the game sends the graphics chip for the next 2 frames (video memory
         * first) to capture_NN.gif next to the game, so a drawing bug can be replayed exactly
         * (DDRX_GIFPLAY=capture_NN.gif). It holds the game's own pictures: for your own
         * debugging only, don't share it publicly. */
        plat_capture_req = 0; char fn[64];
        for (int i = 1; i < 100; i++) { snprintf(fn, sizeof fn, "capture_%02d.gif", i); FILE *t = fopen(fn, "rb"); if (!t) break; fclose(t); }
        gifrec = fopen(fn, "wb"); gifrec_from = n + 1; gifrec_n = 2;
        if (gifrec) fprintf(stderr, "[gs] F12: saving the next 2 frames to %s (frame %d)\n", fn, n + 1);
        { /* and the PS2's main memory (32 MB) as it is now, to compare with an emulator's save state */
          char rn[80]; snprintf(rn, sizeof rn, "%.*s_ram.bin", (int)(strlen(fn) - 4), fn);
          FILE *rf = fopen(rn, "wb"); if (rf) { fwrite(rt_ram, 1, 0x02000000, rf); fclose(rf); fprintf(stderr, "[gs] F12: main memory saved to %s\n", rn); } }
    }
    if (!gifrec) return;
    if (n == gifrec_from) { gifrec_on = 1; fwrite(vram, 4, 1024 * 1024, gifrec); }
    if (gifrec_on) { u32 m[2] = { 0xFFFFFFFEu, (u32)n }; fwrite(m, 4, 2, gifrec);       /* frame mark + display registers */
        extern u64 rt_gs_priv_get(int); u64 pr[16]; for (int i = 0; i < 16; i++) pr[i] = rt_gs_priv_get(i); fwrite(pr, 8, 16, gifrec); }
    if (gifrec_on && n >= gifrec_from + gifrec_n) { fclose(gifrec); gifrec = 0; gifrec_on = 0; fprintf(stderr, "[gs] recording done\n"); }
}
void rt_gs_vblank(void);
void rt_gif_qwords(const u32 *q, u32 nq, int path);         /* defined just below */
int rt_gs_replay(void) {                                    /* DDRX_GIFPLAY=file[:repeat] */
    const char *e = RT_ENV("DDRX_GIFPLAY"); if (!e) return 0;
    char fn[256]; int rep = 1; if (sscanf(e, "%255[^:]:%d", fn, &rep) < 1) return 0;
    FILE *f = fopen(fn, "rb"); if (!f) { fprintf(stderr, "[gs] no %s\n", fn); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    u8 *buf = malloc(sz); if (fread(buf, 1, sz, f) != (size_t)sz) return 1; fclose(f);
    u32 *data = malloc(sz);                                 /* aligned copies of each packet */
    double t0 = plat_time(); long frames = 0;
    for (int r = 0; r < rep; r++) {
        memcpy(vram, buf, 4u << 20);
        for (long o = 4L << 20; o + 8 <= sz; ) {
            u32 h[2]; memcpy(h, buf + o, 8); o += 8;
            if (h[0] == 0xFFFFFFFFu) { rt_gs_vblank(); frames++; continue; }
            if (h[0] == 0xFFFFFFFEu) { extern void rt_gs_priv_set(int, u64); u64 pr[16]; memcpy(pr, buf + o, 128); o += 128;
                for (int i = 0; i < 16; i++) rt_gs_priv_set(i, pr[i]); rt_gs_vblank(); frames++; continue; }
            memcpy(data, buf + o, (size_t)h[1] * 16); o += (long)h[1] * 16;
            rt_gif_qwords(data, h[1], (int)h[0]);
        }
    }
    double t = plat_time() - t0; if (!frames) frames = 1;
    { u64 h = 1469598103934665603ull; for (u32 i = 0; i < 1024 * 1024; i++) h = (h ^ vram[i]) * 1099511628211ull;
      fprintf(stderr, "[gs] video memory fingerprint %016llx\n", (unsigned long long)h); }
    fprintf(stderr, "[gs] replayed %ld frames in %.2f s: %.2f ms per frame (drawing %.2f ms, GPU calls %.2f, textures %.2f)\n",
            frames, t, t * 1000 / frames, rt_prof[7] * 1000 / frames, rt_prof[4] * 1000 / frames, rt_prof[3] * 1000 / frames);
    return 1;
}
void rt_gif_qwords(const u32 *q, u32 nq, int path) {           /* timed for the log: all GS work, GPU calls included */
    if (gifrec_on) { u32 h[2] = { (u32)path, nq }; fwrite(h, 4, 2, gifrec); fwrite(q, 16, nq, gifrec); }
    static int depth; double p0 = depth ? 0 : rt_prof_now(); depth++;
    gif_qwords_(q, nq, path);
    if (!--depth) rt_prof[7] += rt_prof_now() - p0;
}
/* the GIF: take a run of 128-bit words from one of the 3 paths and work through its tags - PACKED and REGLIST register writes, IMAGE data */
static void gif_qwords_(const u32 *q, u32 nq, int path) {
    GifState *g = &gif[path]; cur_path = path;
    { static int tried; if (!tried) { tried = 1; const char *r = RT_ENV("DDRX_RENDERER"); null_render = r && !strcmp(r, "null"); if (!null_render) hw_on = hw_init(); } }
    for (u32 k = 0; k < nq; k++, q += 4) {
        if (!g->active) {
            u64 lo = q[0] | ((u64)q[1] << 32), hi = q[2] | ((u64)q[3] << 32);
            g->nloop = F(lo, 0, 15); g->eop = F(lo, 15, 1); g->flg = F(lo, 58, 2); g->nreg = F(lo, 60, 4); if (!g->nreg) g->nreg = 16;
            for (u32 i = 0; i < 16; i++) g->regs[i] = (hi >> (i * 4)) & 15;
            if (F(lo, 46, 1)) reg_write(0x00, F(lo, 47, 11));     /* PRE: set PRIM */
            g->ri = 0;
            g->active = g->nloop > 0;
            if (g->flg == 2 && g->nloop) g->active = 1;
            continue;
        }
        if (g->flg == 0) {                                         /* PACKED */
            u32 rg = g->regs[g->ri];
            u64 lo = q[0] | ((u64)q[1] << 32), hi = q[2] | ((u64)q[3] << 32);
            switch (rg) {
            case 0x0: reg_write(0x00, lo & 0x7FF); break;
            case 0x1: reg_write(0x01, (q[0] & 255) | ((q[1] & 255) << 8) | ((q[2] & 255) << 16) | ((u64)(q[3] & 255) << 24) | ((u64)*(u32 *)&curq << 32)); break;
            case 0x2: reg_write(0x02, lo); memcpy(&curq, &q[2], 4);
                      R[0x01] = (R[0x01] & 0xFFFFFFFFull) | ((u64)q[2] << 32); break;
            case 0x3: reg_write(0x03, (q[0] & 0x3FFF) | ((u64)(q[1] & 0x3FFF) << 16)); break;
            case 0x4: { u64 v = (q[0] & 0xFFFF) | ((u64)(q[1] & 0xFFFF) << 16) | ((u64)((q[2] >> 4) & 0xFFFFFF) << 32) | ((u64)((q[3] >> 4) & 0xFF) << 56);
                        reg_write((q[3] >> 15) & 1 ? 0x0C : 0x04, v); break; }
            case 0x5: { u64 v = (q[0] & 0xFFFF) | ((u64)(q[1] & 0xFFFF) << 16) | ((u64)q[2] << 32);
                        reg_write((q[3] >> 15) & 1 ? 0x0D : 0x05, v); break; }
            case 0xA: reg_write(0x0A, (u64)((q[3] >> 4) & 0xFF) << 56); break;
            case 0xE: reg_write(hi & 0x7F, lo); break;                         /* A+D */
            case 0xF: break;
            default: reg_write(rg, lo); break;
            }
            if (++g->ri >= g->nreg) { g->ri = 0; if (--g->nloop == 0) g->active = 0; }
        } else if (g->flg == 1) {                                  /* REGLIST: two 64-bit values per qword */
            for (int h = 0; h < 2 && g->active; h++) {
                u64 v = h ? (q[2] | ((u64)q[3] << 32)) : (q[0] | ((u64)q[1] << 32));
                u32 rg = g->regs[g->ri];
                if (rg != 0xE && rg != 0xF) reg_write(rg, v);
                if (++g->ri >= g->nreg) { g->ri = 0; if (--g->nloop == 0) g->active = 0; }
            }
        } else if (g->flg == 2) {                                  /* IMAGE: hand over the whole run at once */
            u32 run = nq - k; if (run > g->nloop) run = g->nloop;
            trx_data((const u8 *)q, 16 * run);
            g->nloop -= run; if (g->nloop == 0) g->active = 0;
            k += run - 1; q += 4 * (run - 1);
        } else { if (--g->nloop == 0) g->active = 0; }
    }
}

/* ------------------------------------------------------------ display / frame dump */
extern u64 rt_gs_priv_get(int i);
/* kernel.c, once per VBlank: show the finished picture (with the FPS, EARLY / LATE and wheel messages), test screenshots, and the 10-second log lines */
/* 120 fps arrows (gs_gl.h has how it works). At each V-blank: is it on (Tab menu, GPU
 * renderer, a song being played); did the game finish a picture since the last one (then the
 * vertex tables move on and the buffers about to be drawn start their shadows afresh); and
 * what is shown, so rt_gs_half can show its shadow half a frame later. */
static struct { u32 fbp, fbw, psm, dbx, dby, w, h; int ok; } h120_last;
static void h120_frame(u32 fbp, u32 fbw, u32 psm, u32 dbx, u32 dby, u32 w, u32 h) {
    extern int rt_in_song(void);
    static int prev = -1, since = 1;
    int drew = frames_drawn != prev; prev = frames_drawn;
    int live = rt_opt_hz120 && rt_in_song();
    hw_flush();
    if (drew) {
        mv_span = since > 4 ? 4 : since; since = 1;
        mv_cur ^= 1; if (live || h120_live) { memset(mvt[mv_cur], 0, sizeof mvt[0]); mv_n[mv_cur] = 0; }   /* (the tables are only filled while it is on) */
    } else since++;
    if (live && !h120_live) { memset(mvt, 0, sizeof mvt); mv_n[0] = mv_n[1] = 0; for (int i = 0; i < NRT; i++) rts[i].sh_ok = 0; h120_nsrc = 0; }
    h120_live = live;
    h120_last.fbp = fbp; h120_last.fbw = fbw; h120_last.psm = psm; h120_last.dbx = dbx; h120_last.dby = dby; h120_last.w = w; h120_last.h = h;
    h120_last.ok = live && h120_dispw;   /* (a repeated picture: no in-between one either - the arrows would jump back) */
    h120_dispw = 0;
}
/* While the Tab menu is open nothing is drawn, sometimes for minutes. On the player's laptop
 * the first frame after closing it then took 0.7 and 0.9 s (log.txt, twice in one session,
 * both times charged to "textures": the first call that has to wait for the graphics card
 * - a texture hand-over - after a pause). ASSUMED cause, not proven: the laptop's graphics
 * card goes to sleep when idle and takes that long to wake. So the menu's loop calls this
 * four times a second: one pixel is read back from the window's picture, which the card
 * has to be awake to answer. Does nothing without the GPU renderer. */
void rt_gs_keepalive(void) {
    int ww, wh; u32 px;
    if (!hw_on || !plat_gl_begin_present(&ww, &wh)) return;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
}
/* Camera test (Timing page, plat_win32.c): fill the game window's next picture with one
 * colour, through the same GPU path the game's pictures take. The caller then shows it
 * (SwapBuffers). 0 when the GPU renderer isn't in use (the caller paints it another way). */
int rt_gs_flash(float r, float g, float b) {
    int ww, wh;
    if (!hw_on || !plat_gl_begin_present(&ww, &wh)) return 0;
    hw_flush();
    glBindFramebuffer(GL_FRAMEBUFFER, 0); glDisable(GL_SCISSOR_TEST); glViewport(0, 0, ww, wh);
    glClearColor(r, g, b, 1); glClear(GL_COLOR_BUFFER_BIT);
    return 1;
}
/* half way between V-blanks (kernel.c): show the shadow of the picture shown last. 1 if shown. */
int rt_gs_half(void) {
    if (!hw_on || !h120_last.ok) return 0;
    h120_last.ok = 0;
    return hw_present_half(h120_last.fbp, h120_last.fbw, h120_last.psm, h120_last.dbx, h120_last.dby, h120_last.w, h120_last.h);
}
/* 120 fps arrows are on right now (kernel.c then schedules the in-between picture) */
/* is there an in-between picture to show before the next V-blank? (kernel.c then wakes for it; on a repeated
 * picture there is none - h120_last.ok is set at this V-blank - so no wake is scheduled for nothing) */
int rt_gs_half_wanted(void) { return h120_live && h120_last.ok; }
/* one V-blank: show the picture the display registers point at (GPU or software), frame dumps and the speed log */
void rt_gs_vblank(void) {
    static int n; static const char *dir; static int every = 30;
    static int from;
    if (!dir) { dir = RT_ENV("DDRX_FRAMES"); if (!dir) dir = ""; const char *e = RT_ENV("DDRX_EVERY"); if (e) every = atoi(e); e = RT_ENV("DDRX_FRAMES_FROM"); if (e) from = atoi(e); }
    n++; gs_frame = n; gifrec_frame(n);
    /* stall log: a frame that took much longer than 1/60 s, and what the time went on.
     * (added to find the hiccups that skip arrows; one line per stall, at most 200) */
    { static double tl, pl[8], cdl, sl[4]; static int nst; extern double rt_cd_time, rt_snd_part[4]; double t = plat_time();
      if (tl && t - tl > 0.0185 && nst < 300 && n > 600) { nst++;   /* (was 25 ms: frames of 20-21 ms made the game skip a frame without the log saying where the time went) */
          fprintf(stderr, "[stall] frame %d took %.0f ms: textures %.0f, GPU calls %.0f, showing %.0f, VU1+drawing %.0f, all drawing %.0f, sound %.0f, movie %.0f, disc reads %.0f, sleeping %.0f ms\n",
                  n, (t - tl) * 1000, (rt_prof[3] - pl[3]) * 1000, (rt_prof[4] - pl[4]) * 1000, (rt_prof[5] - pl[5]) * 1000, (rt_prof[6] - pl[6]) * 1000,
                  (rt_prof[7] - pl[7]) * 1000, (rt_prof[1] - pl[1]) * 1000, (rt_prof[2] - pl[2]) * 1000, (rt_cd_time - cdl) * 1000, (rt_prof[0] - pl[0]) * 1000);
          /* what the sound time went on (the 90-100 ms 'sound' stalls) */
          fprintf(stderr, "[stall]   sound: %.0f samples made (800 = one frame), game's sound driver %.0f ms, its data interrupt %.0f ms, sound card %.0f ms\n",
                  rt_snd_part[3] - sl[3], (rt_snd_part[0] - sl[0]) * 1000, (rt_snd_part[1] - sl[1]) * 1000, (rt_snd_part[2] - sl[2]) * 1000); }
      tl = t; memcpy(pl, rt_prof, sizeof pl); cdl = rt_cd_time; memcpy(sl, rt_snd_part, sizeof sl); }
    /* the game's own frame rate: vblanks in which it drew something (60 = full speed; a game
     * that can't keep up draws every 2nd vblank = 30). Title bar, and log.txt every 10 s. */
    /* hitch log: the game drew every frame for 2+ s and then missed one (it ran late, so a frame
     * repeats on screen). One line per miss, at most 200. */
    { static int prev = -1, run, nsk; static double bt, bs, busy[3]; double t = plat_time();
      busy[2] = busy[1]; busy[1] = busy[0]; busy[0] = bt ? (t - bt) - (rt_prof[0] - bs) : 0; bt = t; bs = rt_prof[0];
      int d = frames_drawn != prev; prev = frames_drawn;
      if (d) run++; else { if (run >= 120 && n > 600 && nsk < 200) { nsk++; fprintf(stderr, "[skip] frame %d: the game missed drawing a frame (it was late; busy %.0f, %.0f, %.0f ms in the last 3 frames)\n", n, busy[2] * 1000, busy[1] * 1000, busy[0] * 1000); } run = 0; } }
    /* The log's figures cover the whole 10 s (changed after a code review: before, the number
     * was only the last second's, so a 10 s line could say 60 with a hitch earlier in it):
     * the average, the worst single second, and the longest time between two pictures the
     * game drew (60 fps = 16.7 ms; a hitch shows up here even when the average is 60). */
    { static int drawn, last_prims, secs, drawn10; static double t0, t10, worst1 = 1e9, lastpic, maxgap; double t = plat_time();
      if (frames_drawn != last_prims) { drawn++; drawn10++; if (lastpic && t - lastpic > maxgap) maxgap = t - lastpic; lastpic = t; }
      last_prims = frames_drawn;
      if (!t0) t0 = t;
      if (!t10) t10 = t;
      if (t - t0 >= 1.0) {
          char title[96]; double fps = drawn / (t - t0);
          if (fps < worst1) worst1 = fps;
          snprintf(title, sizeof title, "DDR X recomp - game %.0f fps (%s)", fps, hw_on ? "GPU" : "software");
          fps_now = (int)(fps + 0.5);
          plat_set_title(title);
          static double pt0; static double last[8];
          if (++secs % 10 == 0) {
              double span = t - pt0; pt0 = t;
              extern u32 rt_dma_kicks[10]; static u32 lastk[10];
              fprintf(stderr, "[speed] DMA starts per second:"); for (int c = 0; c < 10; c++) { fprintf(stderr, " %d:%.0f", c, (rt_dma_kicks[c] - lastk[c]) / span); lastk[c] = rt_dma_kicks[c]; } fputc('\n', stderr);
              fprintf(stderr, "[speed] game %.1f frames per second (10 s average; worst second %.0f; longest gap between pictures %.0f ms) | of the last %.0f s: sleeping %.0f%%, sound %.0f%%, movie %.0f%%, textures %.0f%%, GPU calls %.0f%%, showing %.0f%%\n",
                      drawn10 / (t - t10), worst1, maxgap * 1000, span,
                      100 * (rt_prof[0] - last[0]) / span, 100 * (rt_prof[1] - last[1]) / span, 100 * (rt_prof[2] - last[2]) / span,
                      100 * (rt_prof[3] - last[3]) / span, 100 * (rt_prof[4] - last[4]) / span, 100 * (rt_prof[5] - last[5]) / span);
              drawn10 = 0; t10 = t; worst1 = 1e9; maxgap = 0;   /* (the next 10 s start afresh) */
              { double fm, rm; int gaps;                 /* sound lost in these 10 s: to match a skip you heard with a real drop */
                if (plat_audio_losses(&fm, &rm, &gaps)) fprintf(stderr, "[speed] sound lost: %.0f ms thrown away (every buffer busy), %.0f ms refused by the sound card, %d gap%s (the card ran out)\n", fm, rm, gaps, gaps == 1 ? "" : "s"); }
              { extern u32 rt_vu1_jobs[2]; static u32 lj[2]; u32 ji = rt_vu1_jobs[0] - lj[0], jc = rt_vu1_jobs[1] - lj[1]; lj[0] = rt_vu1_jobs[0]; lj[1] = rt_vu1_jobs[1];
              fprintf(stderr, "[speed] also: VU1 (3D math) %.0f%% (jobs %.0f/s, %.0f%% compiled), all drawing work (incl. GPU calls) %.0f%%\n",
                      100 * (rt_prof[6] - last[6]) / span, (ji + jc) / span, ji + jc ? 100.0 * jc / (ji + jc) : 0.0, 100 * (rt_prof[7] - last[7]) / span); }
              if (hw_on) { extern void hw_stat_line(double); hw_stat_line(span); }
              memcpy(last, rt_prof, sizeof last);
              /* the game's clock: its timer-1 overflow count (u64 at 0x55E9F0, kept by its
               * interrupt handler at 0x182040; each = 65536 BUSCLK cycles). 1.00 = real time. */
              { static u64 lo; u64 o = *(u64 *)(rt_ram + 0x55E9F0);
                if (lo && o >= lo) fprintf(stderr, "[speed] game clock runs at %.2f x real time\n", (o - lo) * 65536.0 / 147456000.0 / span);
                lo = o; }
              { extern void rt_kernel_line(void), rt_ipu_line(void), rt_iop_line(void); rt_kernel_line(); rt_ipu_line(); rt_iop_line(); }
              if (RT_ENV("DDRX_IPUSTAT")) { extern u32 rt_ipu_stat[8]; static u32 l[8];
                fprintf(stderr, "[ipu] per s: resumes %.0f, data waits %.0f (ch4 running %.0f, ch4 off %.0f, done pending %.0f), commands %.0f; last wait: command %08X wants %u bits, has %u\n",
                        (rt_ipu_stat[0] - l[0]) / span, (rt_ipu_stat[1] + rt_ipu_stat[2] + rt_ipu_stat[3] - l[1] - l[2] - l[3]) / span,
                        (rt_ipu_stat[1] - l[1]) / span, (rt_ipu_stat[2] - l[2]) / span, (rt_ipu_stat[3] - l[3]) / span, (rt_ipu_stat[4] - l[4]) / span, rt_ipu_stat[5], rt_ipu_stat[6], rt_ipu_stat[7]);
                memcpy(l, rt_ipu_stat, sizeof l);
                extern u32 rt_ipu_reads_by_thread[64]; static u32 lr[64]; fprintf(stderr, "[ipu] IPU register reads per s by thread:");
                for (int i = 0; i < 64; i++) if (rt_ipu_reads_by_thread[i] != lr[i]) fprintf(stderr, " %d:%.0f", i, (rt_ipu_reads_by_thread[i] - lr[i]) / span);
                memcpy(lr, rt_ipu_reads_by_thread, sizeof lr); fputc('\n', stderr);
                extern void rt_kernel_dump(void); rt_kernel_dump(); }
          }
          t0 = t; drawn = 0;
      } }
    { static int on = -1; static double t0; if (on < 0) on = RT_ENV("DDRX_FPS") != 0;   /* debug: frame rate every 300 frames */
      if (on && n % 300 == 0) { double t = plat_time(); if (t0) fprintf(stderr, "[fps] frame %d: %.1f fps\n", n, 300.0 / (t - t0)); t0 = t; } }
    { const char *e = RT_ENV("DDRX_TEXDUMP");   /* debug: frame,tbp,tbw,psm,w,h -> texdump.pgm (raw values) */
      if (e && atoi(e) == n) { u32 a[6] = {0}; const char *q = e; for (int i = 0; i < 6 && *q; i++) { a[i] = strtoul(q, (char **)&q, 0); if (*q == ',') q++; }
        FILE *f = fopen("texdump.pgm", "wb"); fprintf(f, "P5 %u %u 255\n", a[4], a[5]);
        for (u32 y = 0; y < a[5]; y++) for (u32 x = 0; x < a[4]; x++) fputc(rd(a[1], a[2], a[3], x, y) & 255, f);
        fclose(f); } }
    { static int stop = -1; if (stop < 0) { const char *e = RT_ENV("DDRX_EXITFRAME"); stop = e ? atoi(e) : 0; }   /* debug: quit after N frames */
      if (stop && n >= stop) { fprintf(stderr, "[gs] %d frames in %.1f s\n", n, plat_time()); exit(0); } }
    if (n % 120 == 0 && RT_ENV("DDRX_WATCH")) {          /* debug: print words every 2 s */
        const char *d = RT_ENV("DDRX_WATCH"); fprintf(stderr, "[watch]");
        while (*d) { u32 a = strtoul(d, (char **)&d, 16); fprintf(stderr, " %08X=%08X", a, MR32(a)); if (*d == ',') d++; else break; }
        fputc('\n', stderr);
    }
    if (n == 300 && RT_ENV("DDRX_MEMDUMP")) {            /* debug: DDRX_MEMDUMP=addr,bytes -> /tmp/memdump.bin */
        const char *d = RT_ENV("DDRX_MEMDUMP"); u32 a = strtoul(d, (char **)&d, 16), len = strtoul(d + 1, 0, 16);
        FILE *f = fopen("/tmp/memdump.bin", "wb"); for (u32 i = 0; i < len; i++) { u8 b = MR8(a + i); fwrite(&b, 1, 1, f); } fclose(f);
    }
    if (n % 240 == 0 && RT_ENV("DDRX_VRAMSTAT")) {        /* debug: which 8 KB pages hold non-zero data */
        fprintf(stderr, "[vram]");
        for (int pg = 0; pg < 512; pg++) { int nz = 0; for (int i = 0; i < 2048; i++) nz += (vram[pg * 2048 + i] & 0xFFFFFF) != 0;   /* colour, not alpha */ if (nz) fprintf(stderr, " %X:%d", pg, nz); }
        fputc('\n', stderr);
    }
    /* build the shown picture from the display registers (PMODE / DISPFB / DISPLAY) */
    u64 pmode = rt_gs_priv_get(0), dispfb = rt_gs_priv_get((pmode & 1) ? 7 : 9), display = rt_gs_priv_get((pmode & 1) ? 8 : 10);
    u32 fbp = F(dispfb, 0, 9) * 32, fbw = F(dispfb, 9, 6), psm = F(dispfb, 15, 5), dbx = F(dispfb, 32, 11), dby = F(dispfb, 43, 11);
    if (RT_ENV("DDRX_FBP")) fbp = strtoul(RT_ENV("DDRX_FBP"), 0, 16) * 32;       /* debug: show another buffer */
    u32 magh = F(display, 23, 4) + 1, magv = F(display, 27, 2) + 1;
    u32 w = (F(display, 32, 12) + 1) / magh, h = (F(display, 44, 11) + 1) / magv;
    if (w < 64 || w > 1024) w = 640; if (h < 64 || h > 1024) h = 448;
    static u32 pic[1024 * 1024];
    if (null_render > 0) { if (plat_quit_requested()) exit(0); return; }
    if (hw_on) {                                            /* GPU renderer: show the target; frame dumps read it back */
        u32 dpsm = psm == 1 ? CT24 : psm;
        h120_frame(fbp, fbw, dpsm, dbx, dby, w, h);         /* (120 fps arrows: see gs_gl.h) */
        hw_present(fbp, fbw, dpsm, dbx, dby, w, h);
        if (plat_quit_requested()) exit(0);
        if (!*dir || n % every || n < from) return;
        if (!hw_read_display(fbp, fbw, psm, dbx, dby, w, h, pic)) return;
    } else
    for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) {
        u32 c = rd(fbp, fbw, psm == 2 || psm == 0xA ? psm : psm == 1 ? CT24 : CT32, x + dbx, y + dby);
        if (psm == 2 || psm == 0xA) c = c16to32(c, 0, 0);
        pic[y * w + x] = c | 0xFF000000;
    }
    if (primlog > 0 && n >= primlog - 1 && n < primlog + 4) fprintf(stderr, "[disp] f%d pmode %llX dispfb1 %llX dispfb2 %llX display1 %llX display2 %llX\n", n, (unsigned long long)pmode, (unsigned long long)rt_gs_priv_get(7), (unsigned long long)rt_gs_priv_get(9), (unsigned long long)rt_gs_priv_get(8), (unsigned long long)rt_gs_priv_get(10));
    if (!hw_on) {
        if (fps_overlay_on()) { SwBoxCtx bc = { pic, (int)w, (int)h, h >= 400 ? 2 : 1 }; fps_boxes(sw_box, &bc); }
        if (rt_opt_earlylate) { SwElCtx ec = { pic, (int)w, (int)h }; el_boxes(sw_el_box, &ec); }
        { SwElCtx wc = { pic, (int)w, (int)h }; wheel_boxes(sw_el_box, &wc); stats_boxes(sw_el_box, &wc); if (rt_cal_flash_on()) cal_boxes(sw_el_box, &wc); }
        plat_present(pic, w, h);
        if (plat_quit_requested()) exit(0);
        if (!*dir || n % every || n < from) return;
    }
    char path[512]; snprintf(path, sizeof path, "%s/frame_%05d.ppm", dir, n);
    FILE *f = fopen(path, "wb"); if (!f) return;
    fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (u32 k = 0; k < w * h; k++) { u8 rgb[3] = { pic[k] & 255, (pic[k] >> 8) & 255, (pic[k] >> 16) & 255 }; fwrite(rgb, 1, 3, f); }
    fclose(f);
    if (rt_verbose) fprintf(stderr, "[gs] saved %s (%ux%u, prims so far %d)\n", path, w, h, frames_drawn);
}
