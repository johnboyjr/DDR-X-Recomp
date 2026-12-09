/* DDR X recomp runtime - GPU (OpenGL) renderer for the graphics chip. Included by gs.c (it
 * uses gs.c's video memory, registers and decoding helpers).
 *
 * How it works:
 *  - Frame buffers the game draws into ("render targets") live on the GPU as textures,
 *    SCALE times the PS2 size (DDRX_SCALE=1..4, default 2). Depth buffers too.
 *  - gs.c's copy of video memory stays the master copy for everything else: texture
 *    uploads go there and are decoded into GPU textures (cached, re-decoded when the
 *    8 KB pages they come from are written). A render target that the game later uses as
 *    a texture is sampled straight from the GPU. When the CPU side needs pixels that only
 *    the GPU has (a copy, a CLUT, a texture at an offset), the target is read back first.
 *  - The pixel rules (texture function, alpha test, depth test, the (A-B)*C+D blend with
 *    alpha 0x80 = 1.0, frame mask, FBA, 16-bit frame buffers) are the same integer rules as
 *    the software renderer, done in a shader. Blending reads the frame buffer in the shader
 *    (texture barrier), one primitive at a time.
 * Not done yet: bilinear texture filtering (nearest is used, as in software mode), DATE,
 * fog, dithering, depth buffers used as textures. */
#include "glapi.h"

#define GLFDEF(ret, name, args) PFN_gl##name gl##name;
GLFUNCS(GLFDEF)
#undef GLFDEF
PFN_glTextureBarrier glTextureBarrier;
/* optional: GPU timing for the log (GL 3.3 timer queries) */
typedef unsigned long long GLuint64q; typedef long long GLint64q;
static void (GLAPIENTRY *q_GenQueries)(GLsizei, GLuint *);
static void (GLAPIENTRY *q_QueryCounter)(GLuint, GLenum);
static void (GLAPIENTRY *q_GetQueryObjectiv)(GLuint, GLenum, GLint *);
static void (GLAPIENTRY *q_GetQueryObjectui64v)(GLuint, GLenum, GLuint64q *);
static void (GLAPIENTRY *q_GetInteger64v)(GLenum, GLint64q *);
/* fetch every OpenGL function listed in glapi.h from the driver; 0 (and a log line per missing one) if any is not there */
int gl_load(void *(*get)(const char *)) {
    int ok = 1;
#define GLFLOAD(ret, name, args) if (!(gl##name = (PFN_gl##name)get("gl" #name))) { fprintf(stderr, "[gl] missing gl%s\n", #name); ok = 0; }
    GLFUNCS(GLFLOAD)
#undef GLFLOAD
    glTextureBarrier = (PFN_glTextureBarrier)get("glTextureBarrier");
    if (!glTextureBarrier) glTextureBarrier = (PFN_glTextureBarrier)get("glTextureBarrierNV");
    *(void **)&q_GenQueries = get("glGenQueries"); *(void **)&q_QueryCounter = get("glQueryCounter");
    *(void **)&q_GetQueryObjectiv = get("glGetQueryObjectiv"); *(void **)&q_GetQueryObjectui64v = get("glGetQueryObjectui64v");
    *(void **)&q_GetInteger64v = get("glGetInteger64v");
    return ok;
}

static int S = 2;                 /* scale */
/* one vertex as the GPU gets it. zf: 1 = all corners share z (use it exactly). half_dy: 120 fps
 * arrows - how far (GS units) this shape moves in the in-between picture; the vertex shader
 * adds it only in the shadow pass (u_half_pass), so one upload serves both pictures. */
typedef struct { float x, y, z, r, g, b, a, s, t, q, u, v, zf, half_dy; } GV;
static GLuint prog, vao, vbo, prog_show;
static struct {
    GLint scale, rtsize, ofs, iip, half_pass;
    GLint tme, fst, tfx, tcc, wrap, region, tsize, texrt, texscale, texoff, vid, vsize;
    GLint ate, atst, aref, afailpass, abe, abcd, fix, pabe, colclamp, fba, fbmsk, fb16, dread, hwb;
    GLint tex, dst;
} U;

/* ------------------------------------------------------------ render targets */
typedef struct {
    int used; u32 bp, bw, psm; int depth;          /* depth: a depth buffer (psm = Z format) */
    int w, h;                                      /* PS2 pixels (texture size) */
    int hused;                                     /* rows drawn so far (scissor bottom): the memory it covers */
    GLuint tex, fbo;
    int gpu_newer;                                 /* drawn on the GPU since it was last read back */
    int stale;                                     /* video memory changed: upload again before use */
    int sy0, sy1;                                  /* rows that changed (only those are sent again) */
    u32 last_use;
    GLuint stex, sfbo; int sh_ok;                  /* 120 fps arrows: the shadow copy (see below), and whether it is complete */
} RT;
#define NRT 24
static RT rts[NRT]; static u32 use_clock;
static u32 st_up, st_rb, st_dec, st_prim, st_new, st_draw; static const char *rb_why = "?";   /* counters for DDRX_GLSTAT */
static int fam(u32 psm) { return (psm & 0x0F) >= 2 ? 16 : 32; }   /* CT32/CT24/Z32/Z24 vs CT16/CT16S/Z16/Z16S */
static u32 rt_blocks(const RT *r) { u32 ph = fam(r->psm) == 16 ? 64 : 32; return (u32)r->bw * 32 * ((r->hused + ph - 1) / ph) / (fam(r->psm) == 16 ? 2 : 1); }
/* does a render target (a GPU copy of a stretch of the PS2's video memory) overlap these blocks */
static int rt_overlaps(const RT *r, u32 bp, u32 nblocks) { return bp < r->bp + rt_blocks(r) && r->bp < bp + nblocks; }

static void hw_flush(void);
static u32 ls_draw, ls_prim, ls_dec, ls_up, ls_rb, ls_new;              /* totals for the 10-second log line */
static u32 st_keep;                                                       /* texture decodes that kept their slot's GPU storage (same size) */
/* GPU timing (for the log): a timestamp query after each shown frame. 'frame time' is the
 * GPU's time between finishing two frames (16.7 ms = keeping up with 60); Debug only (DDRX_GPUTIME=1). */
static GLuint gq[8]; static GLint64q gq_sent[8]; static int gq_used[8], gq_i, gq_ok = -1;
static double gq_sum, gq_max, gq_lag, gq_lagmax; static long gq_n, gq_slow; static GLuint64q gq_last;
/* optional GPU timing for the log (DDRX_GPUTIME=1) */
static void gpu_time_mark(void) {
    /* Off unless DDRX_GPUTIME=1: asking the driver for the GPU clock (glGetInteger64v
     * GL_TIMESTAMP) made Intel drivers wait for the GPU every frame - 25-33 ms 'showing' stalls
     * and 40-55 fps. Now only async timestamp queries, read when ready. */
    if (gq_ok < 0) { const char *e = getenv("DDRX_GPUTIME"); gq_ok = e && *e == '1' && q_GenQueries && q_QueryCounter && q_GetQueryObjectiv && q_GetQueryObjectui64v; if (gq_ok) q_GenQueries(8, gq); }
    if (!gq_ok) return;
    for (int k = 0; k < 8; k++) {                          /* collect finished ones, oldest first */
        int j = (gq_i + k) & 7; if (!gq_used[j]) continue;
        GLint av = 0; q_GetQueryObjectiv(gq[j], 0x8867 /* GL_QUERY_RESULT_AVAILABLE */, &av); if (!av) break;
        GLuint64q t; q_GetQueryObjectui64v(gq[j], 0x8866 /* GL_QUERY_RESULT */, &t); gq_used[j] = 0;
        if (gq_last && t > gq_last) { double ms = (t - gq_last) / 1e6; if (ms < 1000) { gq_sum += ms; gq_n++; if (ms > gq_max) gq_max = ms; if (ms > 20) gq_slow++; } }
        gq_last = t;
    }
    if (gq_used[gq_i]) return;                             /* GPU far behind: skip this mark */
    q_QueryCounter(gq[gq_i], 0x8E28); gq_used[gq_i] = 1; gq_i = (gq_i + 1) & 7;
}
/* gs.c: the GPU renderer's part of the 10-second [speed] log lines */
void hw_stat_line(double span) {
    if (gq_n) { fprintf(stderr, "[speed] GPU timing: frame every %.1f ms on average (slowest %.1f ms, %ld over 20 ms)\n", gq_sum / gq_n, gq_max, gq_slow);
                gq_sum = gq_max = gq_lag = gq_lagmax = 0; gq_n = gq_slow = 0; }
    static u32 a, b, c, d, e, f, k;
    static u32 g; extern u32 ls_reuse_(void);
    fprintf(stderr, "[speed] GPU: draws %.0f/s, primitives %.0f/s, texture decodes %.0f/s (reused unchanged %.0f/s, storage kept %.0f/s), uploads %.0f/s, read-backs %.0f/s, new targets %.0f/s\n",
            (ls_draw - a) / span, (ls_prim - b) / span, (ls_dec - c) / span, (ls_reuse_() - g) / span, (st_keep - k) / span, (ls_up - d) / span, (ls_rb - e) / span, (ls_new - f) / span);
    g = ls_reuse_(); a = ls_draw; b = ls_prim; c = ls_dec; d = ls_up; e = ls_rb; f = ls_new; k = st_keep;
}
static void rt_upload(RT *r) {                     /* video memory -> GPU (nearest-scaled) */
    hw_flush(); st_up++; ls_up++;
    if (RT_ENV("DDRX_UPLOG")) { static int k; if (k++ < 80) fprintf(stderr, "[upload-any] f%d %s %04X stale %d rows %d-%d\n", gs_frame, r->depth ? "depth" : "colour", r->bp, r->stale, r->sy0, r->sy1); }
    u32 W = r->w * S, H = r->h * S;
    if (!r->depth) {
        /* colour (a speed-up, mostly for the intro video): send the pixels at PS2 size into a
         * scratch texture and let the GPU enlarge them (nearest, same result as before) */
        static u32 *img; static size_t cap; static GLuint stex, sfbo; static u32 sw, sh;
        size_t need = (size_t)r->w * r->h; if (need > cap) { free(img); img = malloc(need * 4); cap = need; }
        int y0 = 0, y1 = r->h;                             /* only the rows that changed, if known */
        if (r->stale && r->sy1 > r->sy0) { y0 = r->sy0; y1 = r->sy1 < r->h ? r->sy1 : r->h; }
        if (RT_ENV("DDRX_UPLOG")) { static int k; if (k++ < 60) fprintf(stderr, "[upload] f%d target %04X bw %u psm %02X %dx%d rows %d-%d (stale %d)\n", gs_frame, r->bp, r->bw, r->psm, r->w, r->h, y0, y1, r->stale); }   /* debug */
        for (int y = y0; y < y1; y++) { u32 *row = img + (size_t)y * r->w; for (int x = 0; x < r->w; x++) {
            u32 c = rd(r->bp, r->bw, r->psm, x, y);
            if (fam(r->psm) == 16) c = c16to32(c, 0, 0) | ((c & 0x8000) ? 0x80000000u : 0);
            else if (r->psm == CT24) c &= 0xFFFFFF;
            row[x] = c; } }
        if (!stex) { glGenTextures(1, &stex); glGenFramebuffers(1, &sfbo); }
        glBindTexture(GL_TEXTURE_2D, stex);
        if (sw != (u32)r->w || sh != (u32)r->h) {
            sw = r->w; sh = r->h;
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, sw, sh, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
            glBindFramebuffer(GL_FRAMEBUFFER, sfbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, stex, 0);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y0, r->w, y1 - y0, GL_RGBA, GL_UNSIGNED_BYTE, img + (size_t)y0 * r->w);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, sfbo); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, r->fbo);
        glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(0, y0, r->w, y1, 0, y0 * S, W, y1 * S, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        r->stale = 0; r->gpu_newer = 0;
        r->sh_ok = 0;                                      /* (120 fps arrows: the shadow copy is taken again) */
        return;
    }
    /* depth: only the rows that changed, at PS2 size into a scratch depth texture, then
     * enlarged by the GPU (was: every value repeated S x S on the processor, all rows, into
     * a new buffer each time - the intro video does this ~35 times a second) */
    int y0 = 0, y1 = r->h;
    if (r->stale && r->sy1 > r->sy0) { y0 = r->sy0; y1 = r->sy1 < r->h ? r->sy1 : r->h; }
    if (RT_ENV("DDRX_UPLOG")) { static int k; if (k++ < 60) fprintf(stderr, "[upload] f%d depth %04X bw %u psm %02X rows %d-%d\n", gs_frame, r->bp, r->bw, r->psm, y0, y1); }   /* debug */
    static float *fz; static size_t fcap; static GLuint dtex, dfbo; static int dw, dh;
    size_t need = (size_t)r->w * r->h; if (need > fcap) { free(fz); fz = malloc(need * 4); fcap = need; }
    double scale = fam(r->psm) == 16 ? 65536.0 : r->psm == Z24 ? 16777216.0 : 4294967296.0;
    for (int y = y0; y < y1; y++) { float *row = fz + (size_t)y * r->w;
        for (int x = 0; x < r->w; x++) row[x] = (float)(rd(r->bp, r->bw, r->psm, x, y) / scale); }
    if (!dtex) { glGenTextures(1, &dtex); glGenFramebuffers(1, &dfbo); }
    glBindTexture(GL_TEXTURE_2D, dtex);
    if (dw != r->w || dh != r->h) {
        dw = r->w; dh = r->h;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, dw, dh, 0, GL_DEPTH_COMPONENT, GL_FLOAT, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, dfbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dtex, 0);
    }
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y0, r->w, y1 - y0, GL_DEPTH_COMPONENT, GL_FLOAT, fz + (size_t)y0 * r->w);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, dfbo); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, r->fbo);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, y0, r->w, y1, 0, y0 * S, W, y1 * S, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    (void)H;
    r->stale = 0; r->gpu_newer = 0;
}
static void rt_readback(RT *r) {                   /* GPU -> video memory (every S-th pixel) */
    hw_flush();
    if (!r->gpu_newer || r->depth) { r->gpu_newer = 0; return; }
    st_rb++; ls_rb++;
    if (RT_ENV("DDRX_GLSTAT")) fprintf(stderr, "[glstat] read-back of target %04X (%s)\n", r->bp, rb_why);
    u32 W = r->w * S, H = r->h * S;
    u32 *img = malloc((size_t)W * H * 4);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, r->fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, img);
    for (int y = 0; y < r->hused && y < r->h; y++) for (int x = 0; x < r->w; x++) {
        u32 c = img[(size_t)(y * S) * W + x * S];
        if (fam(r->psm) == 16) c = ((c >> 3) & 31) | (((c >> 11) & 31) << 5) | (((c >> 19) & 31) << 10) | ((c >> 31) << 15);
        wr(r->bp, r->bw, r->psm, x, y, c, r->psm == CT24 ? 0xFF000000u : 0);
    }
    free(img);
    gen_bump(r->bp, rt_blocks(r));
    r->gpu_newer = 0;
}
/* some rows only; the GPU copy stays the newer one for the rest */
static void rt_readback_rows(RT *r, int y0, int y1) {
    if (y1 > r->hused) y1 = r->hused; if (y0 >= y1) return;
    hw_flush(); st_rb++; ls_rb++;
    u32 W = r->w * S;
    u32 *img = malloc((size_t)W * (y1 - y0) * S * 4);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, r->fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, y0 * S, W, (y1 - y0) * S, GL_RGBA, GL_UNSIGNED_BYTE, img);
    for (int y = y0; y < y1; y++) for (int x = 0; x < r->w; x++) {
        u32 c = img[(size_t)((y - y0) * S) * W + x * S];
        if (fam(r->psm) == 16) c = ((c >> 3) & 31) | (((c >> 11) & 31) << 5) | (((c >> 19) & 31) << 10) | ((c >> 31) << 15);
        wr(r->bp, r->bw, r->psm, x, y, c, r->psm == CT24 ? 0xFF000000u : 0);
    }
    free(img);
}
/* drop a render target and its GPU objects (after drawing what is still queued) */
static void rt_free(RT *r) {
    if (!r->used) return;
    hw_flush();
    glDeleteTextures(1, &r->tex); glDeleteFramebuffers(1, &r->fbo);
    if (r->sfbo) { glDeleteTextures(1, &r->stex); glDeleteFramebuffers(1, &r->sfbo); r->stex = r->sfbo = 0; r->sh_ok = 0; }
    r->used = 0;
}
/* the target for a frame / depth buffer, made on first use from video memory */
static RT *rt_get(u32 bp, u32 bw, u32 psm, int depth) {
    if (!bw) bw = 1;
    for (int i = 0; i < NRT; i++) {
        RT *r = &rts[i];
        if (r->used && r->bp == bp && r->depth == depth) {
            if (r->bw == bw && fam(r->psm) == fam(psm)) { r->psm = psm; r->last_use = ++use_clock; if (r->stale) rt_upload(r); return r; }
            rt_readback(r); rt_free(r);             /* same memory, other shape: start again from memory */
        }
    }
    RT *r = 0; for (int i = 0; i < NRT; i++) if (!rts[i].used) { r = &rts[i]; break; }
    if (!r) { r = &rts[0]; for (int i = 1; i < NRT; i++) if (rts[i].last_use < r->last_use) r = &rts[i]; rt_readback(r); rt_free(r); }
    memset(r, 0, sizeof *r);
    st_new++; ls_new++;
    r->used = 1; r->bp = bp; r->bw = bw; r->psm = psm; r->depth = depth; r->w = bw * 64; r->h = 1024; r->last_use = ++use_clock;
    if (r->w > 2048) r->w = 2048;
    /* targets that overlap this one in memory: put their pixels back first, then drop them */
    for (int i = 0; i < NRT; i++) if (&rts[i] != r && rts[i].used && rts[i].depth == depth && rt_overlaps(&rts[i], bp, rt_blocks(r)) && rts[i].bp != bp) {
        /* only drop it if it starts inside the new one's first rows (a real overlap, not a neighbour) */
        if (rts[i].bp > bp && rts[i].bp < bp + bw * 32 * 8) { rt_readback(&rts[i]); rt_free(&rts[i]); }
    }
    glGenTextures(1, &r->tex); glBindTexture(GL_TEXTURE_2D, r->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (depth) glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, r->w * S, r->h * S, 0, GL_DEPTH_COMPONENT, GL_FLOAT, 0);
    else glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, r->w * S, r->h * S, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
    glGenFramebuffers(1, &r->fbo); glBindFramebuffer(GL_FRAMEBUFFER, r->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, depth ? GL_DEPTH_ATTACHMENT : GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, r->tex, 0);
    rt_upload(r);
    return r;
}
/* the CPU side is about to read [bp, bp+n) blocks: bring GPU pixels back */
static void rt_readback_rows(RT *r, int y0, int y1);
/* the game is about to read video memory that a render target covers (colour tables, textures drawn by the game): copy that part back from the GPU first */
static void hw_sync_read(u32 bp, u32 nblocks) {
    if (!hw_on) return;
    for (int i = 0; i < NRT; i++) {                        /* small reads (CLUTs): only the page rows involved */
        RT *r = &rts[i];
        if (!r->used || !r->gpu_newer || r->depth || !rt_overlaps(r, bp, nblocks) || nblocks > 64 || bp < r->bp) continue;
        u32 rowb = r->bw * 32, ph = fam(r->psm) == 16 ? 64 : 32;
        int y0 = (int)((bp - r->bp) / rowb * ph), y1 = (int)(((bp + nblocks - r->bp) / rowb + 1) * ph);
        rt_readback_rows(r, y0, y1);
    }
    { static char why[64]; snprintf(why, sizeof why, "CPU reads %04X+%X", bp, nblocks); rb_why = why; }
    for (int i = 0; i < NRT; i++) if (rts[i].used && rts[i].gpu_newer && rt_overlaps(&rts[i], bp, nblocks)) rt_readback(&rts[i]);
}
/* the CPU side wrote [bp, bp+n): targets there must be uploaded again before use */
static void hw_sync_write_before(u32 bp, u32 nblocks) {   /* call before writing: keep GPU-only pixels */
    if (!hw_on) return;
    for (int i = 0; i < NRT; i++) if (rts[i].used && rt_overlaps(&rts[i], bp, nblocks)) {
        RT *r = &rts[i]; rt_readback(r);
        /* which rows of the target the write covers (speed: the intro video changes 448 of
         * a 1024-row target; re-sending all of it each video frame was most of the cost) */
        u32 rowb = r->bw * 32, ph = fam(r->psm) == 16 ? 64 : 32;
        int y0 = bp > r->bp ? (int)((bp - r->bp) / rowb * ph) : 0;
        int y1 = (int)(((bp + nblocks - r->bp) / rowb + 1) * ph);
        if (y1 > r->h) y1 = r->h;
        if (!r->stale) { r->sy0 = y0; r->sy1 = y1; } else { if (y0 < r->sy0) r->sy0 = y0; if (y1 > r->sy1) r->sy1 = y1; }
        r->stale = 1;
    }
}

/* ------------------------------------------------------------ texture cache */
typedef struct { int used; u32 tbp, tbw, psm, tw, th, extra; u32 p0, p1, gen; GLuint tex; u32 last_use; u64 chash, dhash; int from_sh;
                 int vid, vw, vh;
                 u32 aw, ah; } TexE;                      /* aw x ah: the size its GPU storage was made at (0 = none yet) */                 /* vid: a video frame (video smoothing, gs.c), vw x vh of it in use */
static TexE *tex_last;                                   /* the entry tex_get gave last (its caller reads vid / vw / vh) */
#define NTEX 160                                         /* was 96; more room now that a spot can hold several versions */
static TexE texc[NTEX];
static u32 clut_hash;
/* the range of 8 KB video-memory pages a texture can touch (used to notice when a cached texture's source changed) */
static u32 tex_pages(u32 tbp, u32 tbw, u32 psm, u32 tw, u32 th, u32 *p0) {
    /* pages (8 KB) a texture can touch: page size in pixels per format */
    u32 pw = 64, ph = 32;
    if (psm == CT16 || psm == CT16S || psm == Z16 || psm == Z16S) { pw = 64; ph = 64; }
    else if (psm == T8) { pw = 128; ph = 64; }
    else if (psm == T4) { pw = 128; ph = 128; }
    u32 bwpages = (tbw * 64 + pw - 1) / pw; if (!bwpages) bwpages = 1;
    u32 rows = (th + ph - 1) / ph;
    *p0 = tbp / 32;
    return bwpages * rows + 1;
}
/* fingerprint of the raw video memory a texture uses (a speed-up: games copy the same
 * textures in every frame; if the bytes match a converted copy we have, reuse it) */
static u64 pages_hash(u32 p0, u32 n) {
    u64 h = 0x9E3779B97F4A7C15ull;
    for (u32 i = 0; i < n; i++) {
        const u64 *w = (const u64 *)(vram + ((p0 + i) & 511) * 2048);
        for (int k = 0; k < 1024; k += 4) {
            h = (h ^ w[k]) * 0x100000001B3ull; h = (h ^ w[k + 1]) * 0x100000001B3ull;
            h = (h ^ w[k + 2]) * 0x100000001B3ull; h = (h ^ w[k + 3]) * 0x100000001B3ull;
        }
        h ^= h >> 29;
    }
    return h;
}
/* fingerprint of an upload copy (32-bit words). Four sums side by side so the processor can
 * work on them at once (one running sum makes every step wait for the one before). */
static u64 words_hash(const u32 *w, size_t n) {
    u64 a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full, c = 0x165667B19E3779F9ull, d = 0x27D4EB2F165667C5ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        u64 v[4]; memcpy(v, w + i, 32);
        a = (a ^ v[0]) * 0x100000001B3ull; b = (b ^ v[1]) * 0x100000001B3ull;
        c = (c ^ v[2]) * 0x100000001B3ull; d = (d ^ v[3]) * 0x100000001B3ull;
    }
    for (; i < n; i++) a = (a ^ w[i]) * 0x100000001B3ull;
    a ^= a >> 29; b ^= b >> 31; c ^= c >> 27; d ^= d >> 33;
    return (((a * 31 + b) * 31 + c) * 31 + d) ^ (u64)n;
}
static u32 ls_reuse;                                      /* textures reused by content (log) */
static u32 pages_gen(u32 p0, u32 n) { u32 s = 0; for (u32 i = 0; i < n; i++) s += page_gen[(p0 + i) & 511] * (i + 1); return s; }
/* ---- turning video memory (or an upload copy) into a 32-bit picture (tex_get's conversion).
 * First-time conversions were the "textures" hiccups when a song screen came up (57 ms in
 * one frame in the player's log): every pixel went through rd(). Now the common formats go
 * a row at a time. Measured on the Linux test build, menus to the first song: a 1024x512
 * or 1024x1024 conversion takes 0.3-0.9 ms. Sharing one between processor cores was tried
 * and was no faster (they are too short for that), so it is not done. */
typedef struct { const DState *d; u32 *img; u32 tw, th, wdata; Shadow *sh; int fastdec; } TexRows;
static void tex_rows(const TexRows *r) {
    const DState *d = r->d; u32 *img = r->img, tw = r->tw, th = r->th, wdata = r->wdata;
    u32 y0 = 0, y1 = th;
    if (r->sh) {                                /* from the upload as sent: no un-swizzling */
        const Shadow *sh = r->sh; u32 cw = sh->w < tw ? sh->w : tw, ch = sh->h < th ? sh->h : th;
        for (u32 y = y0; y < y1; y++) {
            u32 *dst = img + (size_t)y * tw;
            if (y >= ch) { memset(dst, 0, tw * 4); continue; }   /* rows below the upload: nothing (rarely sampled) */
            const u32 *src = sh->px + (size_t)y * sh->w;
            if (d->tpsm == T8) for (u32 x = 0; x < cw; x++) dst[x] = clut[src[x] & 255];
            else if (d->tpsm == T4) for (u32 x = 0; x < cw; x++) dst[x] = clut[(d->cbase + src[x]) & 511];
            else memcpy(dst, src, cw * 4);
            if (cw < tw) memset(dst + cw, 0, (tw - cw) * 4);
        }
        return;
    }
    if (wdata < tw) for (u32 y = y0; y < y1; y++) memset(&img[(size_t)y * tw + wdata], 0, (tw - wdata) * 4);   /* columns past the buffer width */
    if (r->fastdec) {                           /* the common formats, a row at a time with the in-page address tables */
        const u8 *b8 = (const u8 *)vram; u32 tbp = d->tbp, tbw = d->tbw;
        for (u32 y = y0; y < y1; y++) {
            u32 *dst = img + (size_t)y * tw;
            if (d->tpsm == CT32 || d->tpsm == CT24) {
                const u32 *t = tab32[y & 31]; u32 prow = (y >> 5) * tbw;
                for (u32 x = 0; x < wdata; x++) dst[x] = vram[((tbp + (prow + (x >> 6)) * 32) * 64 + t[x & 63]) & 0xFFFFF];
                if (d->tpsm == CT24) { u32 a0 = d->ta0 << 24; int aem = d->aem;
                    for (u32 x = 0; x < wdata; x++) { u32 c = dst[x] & 0xFFFFFF; dst[x] = c | ((aem && !c) ? 0 : a0); } }
            } else if (d->tpsm == T8) {
                const u32 *t = tab8[y & 63]; u32 prow = (y >> 6) * (tbw >> 1);
                for (u32 x = 0; x < wdata; x++) dst[x] = clut[b8[((tbp + (prow + (x >> 7)) * 32) * 256 + t[x & 127]) & 0x3FFFFF]];
            } else {
                const u32 *t = tab4[y & 127]; u32 prow = (y >> 7) * (tbw >> 1), cb = d->cbase;
                for (u32 x = 0; x < wdata; x++) { u32 nib = ((tbp + (prow + (x >> 7)) * 32) * 512 + t[x & 127]) & 0x7FFFFF;
                    dst[x] = clut[(cb + ((b8[nib >> 1] >> ((nib & 1) * 4)) & 15)) & 511]; }
            }
        }
        return;
    }
    for (u32 y = y0; y < y1; y++) for (u32 x = 0; x < wdata; x++) {   /* the other formats: every pixel through rd() */
        u32 c = rd(d->tbp, d->tbw, d->tpsm, x, y), o;
        switch (d->tpsm) {
        case CT32: o = c; break;
        case CT24: o = (c & 0xFFFFFF) | ((d->aem && !(c & 0xFFFFFF)) ? 0 : d->ta0 << 24); break;
        case CT16: case CT16S: {
            u32 rr = (c & 31) << 3, g = ((c >> 5) & 31) << 3, b = ((c >> 10) & 31) << 3;
            u32 a = (c & 0x8000) ? d->ta1 : ((d->aem && !(c & 0x7FFF)) ? 0 : d->ta0);
            o = rr | (g << 8) | (b << 16) | (a << 24); break; }
        case T8: case T8H: o = clut[c & 255]; break;
        case T4: case T4HL: case T4HH: o = clut[(d->cbase + c) & 511]; break;
        default: o = c;
        }
        img[(size_t)y * tw + x] = o;
    }
}
/* the GPU texture for the current TEX0: from the cache if its source pages and colour table are unchanged, else decoded from video memory (or taken straight from a render target the game drew) */
static GLuint tex_get(void) {
    const DState *d = &DS;
    u32 tw = d->tw > 1024 ? 1024 : d->tw, th = d->th > 1024 ? 1024 : d->th;
    u32 extra = 0;
    if (d->tpsm == T8 || d->tpsm == T8H || d->tpsm == T4 || d->tpsm == T4HL || d->tpsm == T4HH) extra = clut_hash ^ (d->cbase * 0x9E3779B1u);
    else if (d->tpsm == CT24 || d->tpsm == CT16 || d->tpsm == CT16S) extra = d->ta0 | (d->ta1 << 8) | (d->aem << 16);
    int isvid = d->tpsm == CT32 && vid_is(d->tbp, d->tbw);   /* video smoothing: a video frame is converted differently, so it is a different texture */
    if (isvid) extra = 0x56000000u | ((u32)vid.w << 12) | (u32)vid.h;
    u32 p0, np = tex_pages(d->tbp, d->tbw, d->tpsm, tw, th, &p0);
    hw_sync_read(d->tbp, np * 32);
    u32 gen = pages_gen(p0, np);
    TexE *e = 0, *lru = &texc[0]; int nsame = 0;
    for (int i = 0; i < NTEX; i++) {                      /* 1: same place, memory untouched since */
        TexE *t = &texc[i];
        if (t->used && t->tbp == d->tbp && t->tbw == d->tbw && t->psm == d->tpsm && t->tw == tw && t->th == th && t->extra == extra) {
            nsame++; if (t->gen == gen && t->p0 == p0) { t->last_use = ++use_clock; tex_last = t; return t->tex; } }
        if (!t->used || t->last_use < lru->last_use) lru = t;
    }
    /* 2: memory rewritten - same bytes as a copy we have?
     * With an upload copy ("shadow") the texture is made from that copy alone, so the copy is
     * what gets fingerprinted, not the video memory under the texture's whole declared size.
     * (DDR X's arrows are a 1024x512 texture at 0x2F80, where the background video's frames
     * also go: the game uploads both again every frame, the arrows always the same. The
     * memory fingerprint took in the video's leftovers past the arrows' upload, so it never
     * matched and the arrows were converted again every frame - 218 times in 200 frames of a
     * song in a logged test run, with two more textures the same way.) */
    Shadow *shp = 0;                                      /* would the conversion use an upload copy (see below)? must match */
    for (int i = 0; i < NSHADOW; i++) if (shadows[i].valid && shadows[i].bp == d->tbp && shadows[i].bw == d->tbw && shadows[i].psm == d->tpsm) shp = &shadows[i];
    int sh_now = shp ? (int)(shp->w * 4096 + shp->h + 1) : 0;   /* and its size */
    u64 ch;
    if (shp) { if (!shp->hashed) { shp->hash = words_hash(shp->px, (size_t)shp->w * shp->h); shp->hashed = 1; } ch = shp->hash; }
    else ch = pages_hash(p0, np);
    static int reuse = -1; if (reuse < 0) { const char *e = RT_ENV("DDRX_TEXREUSE"); reuse = !(e && e[0] == '0'); }   /* DDRX_TEXREUSE=0: off */
    static int tcheck = -1; if (tcheck < 0) tcheck = RT_ENV("DDRX_TEXCHECK") != 0;   /* test: verify every reuse */
    u64 want_dh = 0; int checking = 0;
    if (nsame && reuse) for (int i = 0; i < NTEX; i++) {
        TexE *t = &texc[i];
        if (t->used && t->chash == ch && t->from_sh == sh_now && t->tbp == d->tbp && t->tbw == d->tbw && t->psm == d->tpsm && t->tw == tw && t->th == th && t->extra == extra) {
            if (tcheck) { want_dh = t->dhash; checking = 1; break; }
            t->gen = gen; t->p0 = p0; t->last_use = ++use_clock; ls_reuse++; tex_last = t; return t->tex; }
    }
    {                                                     /* 3: convert it into the least recently used slot */
        hw_flush();                                       /* a waiting batch might still use that slot */
        e = lru;
        if (!e->used) { glGenTextures(1, &e->tex); e->used = 1; e->aw = e->ah = 0; }
        e->tbp = d->tbp; e->tbw = d->tbw; e->psm = d->tpsm; e->tw = tw; e->th = th; e->extra = extra;
        glBindTexture(GL_TEXTURE_2D, e->tex);
        /* (a slot reused for a texture of the same size keeps its GPU storage: only the pixels are
         * sent again - changed after a code review; making the storage anew each time is extra
         * work for the graphics driver. Every texture here is RGBA8, so the size is all that can differ.) */
        if (e->aw != tw || e->ah != th) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
            e->aw = tw; e->ah = th;
        } else st_keep++;
    }
    e->p0 = p0; e->p1 = p0 + np; e->gen = gen; e->last_use = ++use_clock; e->chash = ch; e->from_sh = sh_now;
    e->vid = isvid; e->vw = vid.w < (int)tw ? vid.w : (int)tw; e->vh = vid.h < (int)th ? vid.h : (int)th; tex_last = e;
    hw_flush(); st_dec++; ls_dec++;
    if (RT_ENV("DDRX_GLSTAT")) { static int k; if (k++ < 3000) fprintf(stderr, "[glstat] decode f%d tbp %04X tbw %u psm %02X %ux%u\n", gs_frame, d->tbp, d->tbw, d->tpsm, tw, th); }
    double tp0 = rt_prof_now();
    /* decode (same rules as tex_fetch, without the wrap): tex_rows above */
    static u32 img[1024 * 1024];
    /* only columns inside the buffer width carry data (a 640-wide movie in a 1024 texture) */
    u32 wdata = d->tbw * 64; if (!wdata || wdata > tw) wdata = tw;
    Shadow *sh = shp;
    if (sh) wdata = 0;                          /* from the upload as sent: no un-swizzling */
    /* Out of video memory, the common formats a row at a time with the in-page address
     * tables (gs.c tabs_init, as the uploads use): the same pixels as the slow loop, which
     * works every pixel's address out from scratch and picks the format again per pixel.
     * (DDRX_DECCHECK=1, test: do both and compare.) */
    int fastdec = wdata && ((d->tpsm == CT32 || d->tpsm == CT24) ? d->tbw >= 1 : (d->tpsm == T8 || d->tpsm == T4) ? (d->tbw >= 2 && !(d->tbw & 1)) : 0);
    if (fastdec) tabs_init();
    { TexRows tr = { d, img, tw, th, wdata, sh, fastdec }; tex_rows(&tr); }
    if (fastdec) {
        static int deccheck = -1; if (deccheck < 0) deccheck = RT_ENV("DDRX_DECCHECK") != 0;
        if (deccheck) { static long ok, bad;
            for (u32 y = 0; y < th; y++) for (u32 x = 0; x < wdata; x++) {
                u32 c = rd(d->tbp, d->tbw, d->tpsm, x, y), o = c;
                if (d->tpsm == CT24) o = (c & 0xFFFFFF) | ((d->aem && !(c & 0xFFFFFF)) ? 0 : d->ta0 << 24);
                else if (d->tpsm == T8) o = clut[c & 255]; else if (d->tpsm == T4) o = clut[(d->cbase + c) & 511];
                if (o != img[y * tw + x]) { if (bad++ < 20) fprintf(stderr, "[deccheck] WRONG psm %02X tbp %04X tbw %u at %u,%u\n", d->tpsm, d->tbp, d->tbw, x, y); y = th; break; }
            }
            if (++ok % 200 == 0 || ok < 3) fprintf(stderr, "[deccheck] %ld conversions compared, %ld wrong\n", ok, bad); }
    }
    if (isvid) vid_deblock(img, (int)tw, e->vw, e->vh);    /* video smoothing: soften the compression's block edges */
    glBindTexture(GL_TEXTURE_2D, e->tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, GL_RGBA, GL_UNSIGNED_BYTE, img);
    rt_prof[3] += rt_prof_now() - tp0;
    if (tcheck) {
        u64 h = 1469598103934665603ull; for (size_t i = 0; i < (size_t)tw * th; i++) h = (h ^ img[i]) * 1099511628211ull;
        e->dhash = h;
        if (checking && h != want_dh) { static int k; if (k++ < 50) fprintf(stderr, "[texcheck] f%d reuse WRONG: tbp %04X tbw %u psm %02X %ux%u shadow %d\n", gs_frame, d->tbp, d->tbw, d->tpsm, tw, th, sh != 0); }
        else if (checking) { static long ok; if (++ok % 500 == 0 || ok < 3) fprintf(stderr, "[texcheck] %ld reuses verified\n", ok); }
    }
    return e->tex;
}

/* ------------------------------------------------------------ shaders */
static const char *VS =
"#version 330 core\n"
"layout(location=0) in vec3 a_pos; layout(location=1) in vec4 a_col; layout(location=2) in vec3 a_stq; layout(location=3) in vec2 a_uv; layout(location=4) in float a_zf; layout(location=5) in float a_half_dy;\n"
"uniform bool u_half_pass; uniform vec2 u_rtsize; uniform vec2 u_ofs; uniform float u_scale;\n"
"out vec4 v_col; flat out vec4 v_fcol; noperspective out vec3 v_stq; noperspective out vec2 v_uv; noperspective out float v_z; flat out float v_zc; flat out float v_zf;\n"
"void main() {\n"
"  vec2 p = ((vec2(a_pos.x, u_half_pass ? a_pos.y + a_half_dy : a_pos.y) - u_ofs) / 16.0 + 0.5) * u_scale;\n"     /* GS samples at whole pixels, GL at centres */
"  gl_Position = vec4(p / (u_rtsize * u_scale) * 2.0 - 1.0, 0.0, 1.0);\n"
"  v_col = a_col; v_fcol = a_col; v_stq = a_stq; v_uv = a_uv; v_z = a_pos.z; v_zc = a_pos.z; v_zf = a_zf;\n"
"}\n";
static const char *FS =
"#version 330 core\n"
"in vec4 v_col; flat in vec4 v_fcol; noperspective in vec3 v_stq; noperspective in vec2 v_uv; noperspective in float v_z; flat in float v_zc; flat in float v_zf;\n"
"uniform int u_iip;\n"
"uniform int u_tme, u_fst, u_tfx, u_tcc; uniform ivec4 u_wrap; uniform ivec4 u_region; uniform ivec2 u_tsize;\n"
"uniform int u_texrt; uniform float u_texscale; uniform vec2 u_texoff;\n"
"uniform int u_vid; uniform ivec2 u_vsize;\n"   /* video smoothing (gs.c): the texture is a video frame, u_vsize of it in use */
"uniform int u_ate, u_atst, u_aref, u_afailpass;\n"
"uniform int u_abe; uniform ivec4 u_abcd; uniform int u_fix, u_pabe, u_colclamp, u_fba; uniform uint u_fbmsk; uniform int u_fb16, u_dread;\n"
"uniform sampler2D u_tex; uniform sampler2D u_dst;\n"
"uniform int u_hwb;\n"   /* 1/2/3: GPU blending does the Cd part (see hw_blend_mode) */
"layout(location = 0, index = 0) out vec4 o_col;\n"
"layout(location = 0, index = 1) out vec4 o_fac;\n"
"int wrapc(int c, int mode, int size, int mn, int mx) {\n"
"  if (mode == 0) return c & (size - 1);\n"
"  if (mode == 1) return clamp(c, 0, size - 1);\n"
"  if (mode == 2) return clamp(c, mn, mx);\n"
"  return (c & mn) | mx;\n"
"}\n"
"ivec4 tofix(vec4 c) { return ivec4(floor(c * 255.0 + 0.5)); }\n"
/* video smoothing: Catmull-Rom weights of the 4 pixels around a point f of the way from the 2nd to the 3rd */
"vec4 crw(float f) { return vec4(((-0.5 * f + 1.0) * f - 0.5) * f, (1.5 * f - 2.5) * f * f + 1.0, ((-1.5 * f + 2.0) * f + 0.5) * f, (0.5 * f - 0.5) * f * f); }\n"
"void main() {\n"
"  ivec4 col = ivec4(u_iip != 0 ? clamp(floor(v_col + 0.5), 0.0, 255.0) : v_fcol);\n"
"  ivec4 o = col;\n"
"  if (u_tme != 0) {\n"
"    vec2 fc = u_fst != 0 ? v_uv / 16.0 : (v_stq.z != 0.0 ? v_stq.xy / v_stq.z : v_stq.xy) * vec2(u_tsize);\n"
"    ivec2 ic = ivec2(floor(fc));\n"
"    ivec2 w = ivec2(wrapc(ic.x, u_wrap.x, u_tsize.x, u_region.x, u_region.y), wrapc(ic.y, u_wrap.y, u_tsize.y, u_region.z, u_region.w));\n"
"    ivec4 t;\n"
"    if (u_texrt != 0) t = tofix(texelFetch(u_tex, ivec2(floor((vec2(w) + fract(fc) + u_texoff) * u_texscale)), 0));\n"
"    else t = tofix(texelFetch(u_tex, w, 0));\n"
"    if (u_vid != 0 && u_texrt == 0) {\n"          /* a video frame: from the 16 pixels around the point (inside the frame), alpha as before */
"      vec2 p = fc - 0.5; ivec2 b = ivec2(floor(p)); vec4 wx = crw(fract(p.x)), wy = crw(fract(p.y)); vec3 acc = vec3(0.0);\n"
"      for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++)\n"
"        acc += wx[i] * wy[j] * texelFetch(u_tex, clamp(b + ivec2(i - 1, j - 1), ivec2(0), u_vsize - 1), 0).rgb;\n"
"      t.rgb = tofix(vec4(clamp(acc, 0.0, 1.0), 0.0)).rgb;\n"
"    }\n"
"    ivec3 r;\n"
"    if (u_tfx == 0) r = (t.rgb * col.rgb) >> 7; else if (u_tfx == 1) r = t.rgb; else r = ((t.rgb * col.rgb) >> 7) + col.a;\n"
"    o.rgb = min(r, 255);\n"
"    if (u_tfx == 0) o.a = u_tcc != 0 ? (t.a * col.a) >> 7 : col.a;\n"
"    else if (u_tfx == 1) o.a = u_tcc != 0 ? t.a : col.a;\n"
"    else if (u_tfx == 2) o.a = u_tcc != 0 ? t.a + col.a : col.a;\n"
"    else o.a = u_tcc != 0 ? t.a : col.a;\n"
"    o.a = min(o.a, 255);\n"
"  }\n"
"  if (u_ate != 0) {\n"
"    int a = o.a, ref = u_aref; bool pass = true;\n"
"    if (u_atst == 0) pass = false; else if (u_atst == 2) pass = a < ref; else if (u_atst == 3) pass = a <= ref;\n"
"    else if (u_atst == 4) pass = a == ref; else if (u_atst == 5) pass = a >= ref; else if (u_atst == 6) pass = a > ref; else if (u_atst == 7) pass = a != ref;\n"
"    if ((u_afailpass == 0) != pass) discard;\n"
"  }\n"
"  gl_FragDepth = v_zf > 0.5 ? v_zc : v_z;\n"
"  ivec4 d = ivec4(0);\n"
"  if (u_dread != 0) d = tofix(texelFetch(u_dst, ivec2(gl_FragCoord.xy), 0));\n"
"  o_fac = vec4(0.0);\n"
"  if (u_hwb != 0) {\n"          /* source part of ((A-B)*C>>7)+D here; the GPU adds/subtracts the frame-buffer part */
"    int cc = u_abcd.z == 0 ? o.a : u_fix;\n"
"    ivec3 A = u_abcd.x == 0 ? o.rgb : ivec3(0);\n"
"    ivec3 B = u_abcd.y == 0 ? o.rgb : ivec3(0);\n"
"    ivec3 D = u_abcd.w == 0 ? o.rgb : ivec3(0);\n"
"    ivec3 r = (((A - B) * cc) >> 7) + D;\n"
"    if (u_hwb == 2) r = -r;\n"
"    o.rgb = clamp(r, 0, 255);\n"
"    o_fac = vec4(min(float(cc) / 128.0, 1.0));\n"
"  } else\n"
"  if (u_abe != 0 && (u_pabe == 0 || (o.a & 0x80) != 0)) {\n"
"    int cc = u_abcd.z == 0 ? o.a : u_abcd.z == 1 ? d.a : u_fix;\n"
"    ivec3 A = u_abcd.x == 0 ? o.rgb : u_abcd.x == 1 ? d.rgb : ivec3(0);\n"
"    ivec3 B = u_abcd.y == 0 ? o.rgb : u_abcd.y == 1 ? d.rgb : ivec3(0);\n"
"    ivec3 D = u_abcd.w == 0 ? o.rgb : u_abcd.w == 1 ? d.rgb : ivec3(0);\n"
"    ivec3 r = (((A - B) * cc) >> 7) + D;\n"
"    o.rgb = u_colclamp != 0 ? clamp(r, 0, 255) : (r & 255);\n"
"  }\n"
"  if (u_fba != 0) o.a |= 0x80;\n"
"  if (u_fb16 != 0) { o.rgb = (o.rgb >> 3) << 3; o.a = (o.a & 0x80) != 0 ? 0x80 : 0; }\n"
"  uint c = uint(o.r) | (uint(o.g) << 8) | (uint(o.b) << 16) | (uint(o.a) << 24);\n"
"  if (u_fbmsk != 0u) { uint dc = uint(d.r) | (uint(d.g) << 8) | (uint(d.b) << 16) | (uint(d.a) << 24); c = (c & ~u_fbmsk) | (dc & u_fbmsk); }\n"
"  o_col = vec4(float(c & 255u), float((c >> 8) & 255u), float((c >> 16) & 255u), float(c >> 24)) / 255.0;\n"
"}\n";
static const char *VS_SHOW =
"#version 330 core\n"
"uniform vec4 u_src;\n"          /* x0 y0 x1 y1 in source texture coordinates (0..1) */
"out vec2 v_t;\n"
"void main() { vec2 p = vec2((gl_VertexID & 1) != 0 ? 1.0 : 0.0, (gl_VertexID & 2) != 0 ? 1.0 : 0.0);\n"
"  v_t = mix(u_src.xy, u_src.zw, vec2(p.x, 1.0 - p.y)); gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
static const char *FS_SHOW =
"#version 330 core\n"
"in vec2 v_t; uniform sampler2D u_tex; out vec4 o; void main() { o = vec4(texture(u_tex, v_t).rgb, 1.0); }\n";

/* compile and link one shader program; logs the driver's message and returns 0 if it fails */
static GLuint compile(const char *vs, const char *fs) {
    GLuint p = glCreateProgram(); const char *src[2] = { vs, fs }; GLenum ty[2] = { GL_VERTEX_SHADER, GL_FRAGMENT_SHADER };
    for (int i = 0; i < 2; i++) {
        GLuint s = glCreateShader(ty[i]); glShaderSource(s, 1, &src[i], 0); glCompileShader(s);
        GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) { char log[2048]; glGetShaderInfoLog(s, sizeof log, 0, log); fprintf(stderr, "[gl] shader error: %s\n", log); return 0; }
        glAttachShader(p, s);
    }
    glLinkProgram(p);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[2048]; glGetProgramInfoLog(p, sizeof log, 0, log); fprintf(stderr, "[gl] link error: %s\n", log); return 0; }
    return p;
}

/* ------------------------------------------------------------ start-up */
int plat_gl_init(void); void *plat_gl_proc(const char *);
/* start the GPU renderer: OpenGL context, functions, shaders, buffers. Returns 0 to fall back to the software renderer (also with DDRX_RENDERER=sw). */
static int hw_init(void) {
    const char *r = RT_ENV("DDRX_RENDERER");
    if (r && !strcmp(r, "sw")) return 0;
    if (!plat_gl_init()) { fprintf(stderr, "[gl] no OpenGL 3.3 here: using the software renderer\n"); return 0; }
    if (!gl_load(plat_gl_proc)) { fprintf(stderr, "[gl] OpenGL functions missing: using the software renderer\n"); return 0; }
    if (!glTextureBarrier) fprintf(stderr, "[gl] no texture barrier: blending may be slightly off\n");
    prog = compile(VS, FS); prog_show = compile(VS_SHOW, FS_SHOW);
    if (!prog || !prog_show) { fprintf(stderr, "[gl] shaders failed: using the software renderer\n"); return 0; }
    const char *sc = RT_ENV("DDRX_SCALE"); if (sc) { S = atoi(sc); if (S < 1) S = 1; if (S > 4) S = 4; }
    fprintf(stderr, "[gl] GPU renderer: %s (%s), scale %dx\n", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION), S);
#define UL(n) U.n = glGetUniformLocation(prog, "u_" #n)
    UL(half_pass); UL(scale); UL(rtsize); UL(ofs); UL(iip); UL(tme); UL(fst); UL(tfx); UL(tcc); UL(wrap); UL(region); UL(tsize);
    UL(texrt); UL(texscale); UL(texoff); UL(vid); UL(vsize); UL(ate); UL(atst); UL(aref); UL(afailpass); UL(abe); UL(abcd); UL(fix); UL(pabe); UL(colclamp);
    UL(fba); UL(fbmsk); UL(fb16); UL(dread); UL(hwb); UL(tex); UL(dst);
#undef UL
    glGenVertexArrays(1, &vao); glBindVertexArray(vao);
    glGenBuffers(1, &vbo); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)0);  glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)12); glEnableVertexAttribArray(1);
    glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)28); glEnableVertexAttribArray(2);
    glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)40); glEnableVertexAttribArray(3);
    glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)48); glEnableVertexAttribArray(4);
    glVertexAttribPointer(5, 1, GL_FLOAT, GL_FALSE, sizeof(GV), (void *)52); glEnableVertexAttribArray(5);
    glDisable(GL_CULL_FACE);
    return 1;
}

/* ------------------------------------------------------------ drawing */
static GV vbuf[6 * 4096]; static int vn;
/* ------------------------------------------------------------ arrows at 120 fps (Tab menu)
 * The game draws 60 pictures a second. A screen that shows 120 can get one more in between,
 * with the moving things - the arrows - half a frame further on. How:
 *  - Every textured vertex drawn into a picture that is shown is noted (texture, x, texture
 *    position) with its height on screen. The same arrow in the next picture has the same
 *    texture, x and texture position, a little higher or lower: matched to the nearest one
 *    of last picture's (within 48 pixels), the difference is how far it moved in a frame.
 *    Things that didn't move (the step zone) or that changed shape or place sideways
 *    (judgments, the dancer) don't match or move 0, and stay put.
 *  - Everything drawn into a shown picture is also drawn into a shadow copy of it, with each
 *    vertex moved on by half of its move (a vertex that matched nothing: not moved).
 *  - Half way to the next V-blank (kernel.c) the shadow copy is shown (hw_present_half).
 * Only while a song is being played, and only with the GPU renderer. The extra picture is
 * worked out ahead from the last two (no added delay); a picture the game drew late (a
 * skipped frame) is spread over the time it covered. Measured on a recorded song frame:
 * arrows moving 2-3 pixels a frame matched, the four step-zone arrows stayed at 0. */
int rt_opt_hz120;                                   /* the Tab menu option (0 off) */
static u32 h120_disp[2];                            /* the last two frame buffers shown (DISPFB) */
static int h120_live;                               /* this frame: shadows are being drawn */
typedef struct { u32 key; float y; } MVert;
#define MV_N 32768                                  /* (power of 2) vertices noted per picture */
static MVert mvt[2][MV_N]; static int mv_cur, mv_n[2]; static float mv_span = 1;   /* mv_span: V-blanks between the last two pictures */
static u32 mv_key(const DState *d, const GV *g, int with_uv) {   /* with_uv 0: texture and x only (an arrow whose colour frame changed) */
    u32 h = 2166136261u, v[5] = { d->tme ? d->tbp | 0x10000u : 0, (u32)(s32)g->x, 0, 0, (d->prim & 7) | (with_uv ? 0 : 0x100) };
    if (!with_uv) ; else if (d->tme && d->fst) { v[2] = (u32)(s32)g->u; v[3] = (u32)(s32)g->v; } else { memcpy(&v[2], &g->s, 4); memcpy(&v[3], &g->t, 4); }
    for (int i = 0; i < 5; i++) { h ^= v[i]; h *= 16777619u; }
    return h | 1;                                   /* (0 = empty slot) */
}
/* 120 fps arrows: note a vertex of this picture (key from mv_key) with its height */
static void mv_put(u32 key, float y) {
    MVert *t = mvt[mv_cur]; if (mv_n[mv_cur] >= MV_N / 2) return;
    for (u32 i = key & (MV_N - 1);; i = (i + 1) & (MV_N - 1)) if (!t[i].key) { t[i].key = key; t[i].y = y; mv_n[mv_cur]++; return; }
}
static float mv_shift(u32 key, float y, int *found) {   /* half of this vertex's move per V-blank */
    MVert *t = mvt[mv_cur ^ 1]; float best = 1e9f, d = 0;
    for (u32 i = key & (MV_N - 1); t[i].key; i = (i + 1) & (MV_N - 1))
        if (t[i].key == key) { float e = y - t[i].y; if (fabsf(e) < fabsf(best)) best = e; }
    *found = fabsf(best) <= 48 * 16;
    if (*found) d = best / (2 * mv_span);
    return d;
}
/* how far one primitive moves in the in-between picture (0 = it stays): only a primitive whose corners all moved the same
 * way (an arrow sliding up or down) is moved; anything else (a 3D dancer turning, a stretching
 * effect) stays as drawn, so nothing gets bent out of shape. */
static float mv_prim(const DState *d, const GV *vs, int n) {
    float s[8]; int ok = n <= 8;
    for (int i = 0; i < n && ok; i++) {
        int f; u32 k1 = mv_key(d, &vs[i], 1), k2 = mv_key(d, &vs[i], 0);
        s[i] = mv_shift(k1, vs[i].y, &f);
        if (!f) s[i] = mv_shift(k2, vs[i].y, &f);
        if (!f || fabsf(s[i] - s[0]) > 8) ok = 0;            /* (8 = half a pixel: GS units are 1/16 pixel) */
    }
    if (ok) { float g = 16.0f / S; s[0] = floorf(s[0] / g + 0.5f) * g; }   /* (whole screen pixels: a part-pixel move showed a sliver of the next picture in the texture under the arrow) */
    for (int i = 0; i < n; i++) { mv_put(mv_key(d, &vs[i], 1), vs[i].y); mv_put(mv_key(d, &vs[i], 0), vs[i].y); }
    return ok ? s[0] : 0;
}
/* The game draws the picture in a buffer of its own and at the end copies it into the one
 * that is shown (DDR X: drawn at 0x1180, copied to 0 - from a recorded song frame). Such a
 * buffer, copied into a shown one, is followed too: its shadow is what the copy's shadow
 * copies from. */
static u32 h120_src[4]; static int h120_nsrc;
static int h120_dispw;                                 /* something was drawn into a shown buffer since the last V-blank (a new picture to show) */
static int h120_target(const RT *r) {
    if (!h120_live || r->depth) return 0;
    if (r->bp == h120_disp[0] || r->bp == h120_disp[1]) return 1;
    for (int i = 0; i < h120_nsrc; i++) if (r->bp == h120_src[i]) return 1;
    return 0;
}
static RT *h120_texrt(int tme, int texrt, GLuint tex) {   /* the frame buffer a batch takes its texture from (or 0) */
    if (!tme || !texrt) return 0;
    for (int i = 0; i < NRT; i++) if (rts[i].used && !rts[i].depth && rts[i].tex == tex) return &rts[i];
    return 0;
}
static void h120_shadow_sync(RT *r) {               /* make the shadow (if missing) and copy the picture into it */
    if (!r->sfbo) {
        glGenTextures(1, &r->stex); glBindTexture(GL_TEXTURE_2D, r->stex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, r->w * S, r->h * S, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
        glGenFramebuffers(1, &r->sfbo); glBindFramebuffer(GL_FRAMEBUFFER, r->sfbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, r->stex, 0);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, r->fbo); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, r->sfbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, r->w * S, r->h * S, 0, 0, r->w * S, r->h * S, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    r->sh_ok = 1;
}
/* a PS2 depth value as 0..1 for its depth format */
static float zn(u32 z, u32 zpsm) { return (float)((double)z / (fam(zpsm) == 16 ? 65536.0 : zpsm == Z24 ? 16777216.0 : 4294967296.0)); }
/* one PS2 vertex as the GPU vertex layout (position, depth, colour, texture coordinates) */
static GV gv(const Vtx *v, u32 col, u32 z, u32 zpsm) {
    GV g = { (float)v->x, (float)v->y, zn(z, zpsm), (float)(col & 255), (float)((col >> 8) & 255), (float)((col >> 16) & 255), (float)(col >> 24),
             v->s, v->t, v->q, (float)v->u, (float)v->v, 0.0f };
    return g;
}
/* one primitive: set the state, draw (blending / masks read the frame buffer: barrier each time) */
/* Primitives with the same state are drawn together (one draw call per batch); a batch is
 * drawn when the state changes, or before anything reads or changes the GPU copies. A
 * primitive that reads the frame buffer (blending, masks) is drawn on its own after a
 * texture barrier, so it sees what was drawn before it. */
typedef struct {
    RT *fb, *zb; GLuint tex; int texrt; float texoff_y;
    int sc[4]; float ofx, ofy;
    int iip, tme, fst, tfx, tcc, wms, wmt, region[4], tw, th;
    int ate, atst, aref, afail, abe, abcd[4], fix, pabe, colclamp, fba, fb16, dread, ztst, zmsk; u32 fbmsk;
    int hwb, hwdst;                            /* GPU blending: equation kind and the Cd factor */
    int vid, vw, vh;                           /* video smoothing: the texture is a video frame, vw x vh of it in use */
} BKey;
static BKey bkey; static int bn;               /* vertices waiting in vbuf */
/* screen boxes of the frame-buffer-reading primitives in this batch: one that doesn't touch
 * any of them can join (it can't read a pixel the batch writes) */
static int bbox[128][4]; static int nbox;
static void hw_flush_(void);
/* draw the queued triangles now (time is added to rt_prof[4]) */
static void hw_flush(void) { if (!bn) return; double p0 = rt_prof_now(); hw_flush_(); rt_prof[4] += rt_prof_now() - p0; }
/* the draw call for the queued batch: bind the targets and texture, set scissor / depth / blend / write masks from the batch's state, pick the shader, draw */
static void hw_flush_(void) {
    const BKey *k = &bkey;
    RT *fb = k->fb, *zb = k->zb;
    if (h120_target(fb) && !fb->sh_ok) h120_shadow_sync(fb);   /* 120 fps arrows: the shadow starts as the picture is now (before this batch) */
    glBindFramebuffer(GL_FRAMEBUFFER, fb->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, zb ? zb->tex : 0, 0);
    glViewport(0, 0, fb->w * S, fb->h * S);
    glEnable(GL_SCISSOR_TEST);
    glScissor(k->sc[0] * S, k->sc[1] * S, (k->sc[2] - k->sc[0] + 1) * S, (k->sc[3] - k->sc[1] + 1) * S);
    glUseProgram(prog);
    glUniform1i(U.half_pass, 0);
    glUniform1f(U.scale, (float)S);
    glUniform2f(U.rtsize, (float)fb->w, (float)fb->h);
    glUniform2f(U.ofs, k->ofx, k->ofy);
    glUniform1i(U.iip, k->iip);
    glUniform1i(U.tme, k->tme); glUniform1i(U.fst, k->fst); glUniform1i(U.tfx, k->tfx); glUniform1i(U.tcc, k->tcc);
    glUniform4i(U.wrap, k->wms, k->wmt, 0, 0); glUniform4i(U.region, k->region[0], k->region[1], k->region[2], k->region[3]);
    glUniform2i(U.tsize, k->tw, k->th);
    glActiveTexture(GL_TEXTURE0); glUniform1i(U.tex, 0);
    glBindTexture(GL_TEXTURE_2D, k->tme ? k->tex : 0);
    glUniform1i(U.vid, k->vid); glUniform2i(U.vsize, k->vw > 0 ? k->vw : 1, k->vh > 0 ? k->vh : 1);
    glUniform1i(U.texrt, k->texrt); glUniform1f(U.texscale, (float)S); glUniform2f(U.texoff, 0.0f, k->texoff_y);
    glUniform1i(U.ate, k->ate); glUniform1i(U.atst, k->atst); glUniform1i(U.aref, k->aref);
    glUniform1i(U.abe, k->abe); glUniform4i(U.abcd, k->abcd[0], k->abcd[1], k->abcd[2], k->abcd[3]); glUniform1i(U.fix, k->fix);
    glUniform1i(U.pabe, k->pabe); glUniform1i(U.colclamp, k->colclamp); glUniform1i(U.fba, k->fba);
    glUniform1i(U.fb16, k->fb16); glUniform1ui(U.fbmsk, k->fbmsk == 0xFFFFFFFFu ? 0 : k->fbmsk);
    glUniform1i(U.dread, k->dread); glUniform1i(U.hwb, k->hwb);
    if (k->hwb) {
        static const GLenum eq[4] = { GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_REVERSE_SUBTRACT, GL_FUNC_SUBTRACT };
        glEnable(GL_BLEND); glBlendEquationSeparate(eq[k->hwb], GL_FUNC_ADD);
        glBlendFuncSeparate(GL_ONE, (GLenum)k->hwdst, GL_ONE, GL_ZERO);   /* alpha: the source alpha is written as is */
    } else glDisable(GL_BLEND);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, fb->tex); glUniform1i(U.dst, 1); glActiveTexture(GL_TEXTURE0);
    if (zb) {
        glEnable(GL_DEPTH_TEST);
        static const GLenum f[4] = { GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER };
        glDepthFunc(f[k->ztst]);
    } else glDisable(GL_DEPTH_TEST);
    glBindVertexArray(vao); glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, bn * sizeof(GV), vbuf, GL_STREAM_DRAW);
    /* pass 1: pixels that pass the alpha test; pass 2: those that fail, with a non-KEEP mode */
    for (int pass = 0; pass < (k->ate && k->afail ? 2 : 1); pass++) {
        int zw = zb && !k->zmsk, cw = k->fbmsk != 0xFFFFFFFFu, ca = 1;
        if (pass == 1) {
            if (k->afail == 1) zw = 0;                                     /* FB only */
            else if (k->afail == 2) cw = 0;                                /* Z only */
            else { zw = 0; ca = 0; }                                       /* RGB only */
        }
        if (!cw && !zw) continue;
        glUniform1i(U.afailpass, pass);
        glDepthMask(zw ? GL_TRUE : GL_FALSE);
        if (k->hwb && k->fbmsk == 0xFF000000u) ca = 0;                    /* alpha masked (24-bit frame buffer) */
        glColorMask(cw, cw, cw, cw && ca);
        if (k->dread && glTextureBarrier) glTextureBarrier();
        glDrawArrays(GL_TRIANGLES, 0, bn); st_draw++; ls_draw++;
    }
    glColorMask(1, 1, 1, 1); glDepthMask(GL_TRUE);
    if (h120_target(fb)) {                               /* 120 fps arrows: the same batch into the shadow, moved on */
        if (fb->bp == h120_disp[0] || fb->bp == h120_disp[1]) h120_dispw = 1;
        glBindFramebuffer(GL_FRAMEBUFFER, fb->sfbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, zb ? zb->tex : 0, 0);
        glEnable(GL_SCISSOR_TEST);
        glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, fb->stex); glActiveTexture(GL_TEXTURE0);
        { RT *src = h120_texrt(k->tme, k->texrt, k->tex);                       /* copying from a buffer with a shadow: from its shadow */
          if (src && src != fb && (src->bp == h120_disp[0] || src->bp == h120_disp[1] || !h120_target(src))) src = 0;
          if (src == fb) glBindTexture(GL_TEXTURE_2D, fb->stex);
          else if (src && src->sfbo && src->sh_ok) glBindTexture(GL_TEXTURE_2D, src->stex);
          if (!src && (fb->bp == h120_disp[0] || fb->bp == h120_disp[1])) {   /* (learn: a buffer copied into a shown one) */
              RT *s2 = h120_texrt(k->tme, k->texrt, k->tex); int have = 0;
              if (s2 && !s2->depth && s2->bp != h120_disp[0] && s2->bp != h120_disp[1]) {
                  for (int i = 0; i < h120_nsrc; i++) have |= h120_src[i] == s2->bp;
                  if (!have && h120_nsrc < 4) h120_src[h120_nsrc++] = s2->bp;
              }
          } }
        if (zb) { static const GLenum f2[4] = { GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GEQUAL }; glDepthFunc(f2[k->ztst]); }   /* (depth already written by the picture's pass: equal passes) */
        if (k->hwb) { static const GLenum eq[4] = { GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_REVERSE_SUBTRACT, GL_FUNC_SUBTRACT };
                      glEnable(GL_BLEND); glBlendEquationSeparate(eq[k->hwb], GL_FUNC_ADD); glBlendFuncSeparate(GL_ONE, (GLenum)k->hwdst, GL_ONE, GL_ZERO); }
        glUniform1i(U.half_pass, 1);
        for (int pass = 0; pass < (k->ate && k->afail ? 2 : 1); pass++) {
            int cw = k->fbmsk != 0xFFFFFFFFu, ca = 1;
            if (pass == 1) { if (k->afail == 2) cw = 0; else if (k->afail != 1) ca = 0; }
            if (!cw) continue;
            glUniform1i(U.afailpass, pass);
            glDepthMask(GL_FALSE);
            if (k->hwb && k->fbmsk == 0xFF000000u) ca = 0;
            glColorMask(cw, cw, cw, cw && ca);
            if (k->dread && glTextureBarrier) glTextureBarrier();
            glDrawArrays(GL_TRIANGLES, 0, bn);
        }
        glColorMask(1, 1, 1, 1); glDepthMask(GL_TRUE);
        if (k->hwb) glDisable(GL_BLEND);
        glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, fb->tex); glActiveTexture(GL_TEXTURE0);
    } else if (fb->sh_ok && !fb->depth) fb->sh_ok = 0;    /* drawn without its shadow: it isn't complete any more */
    if (k->fbmsk != 0xFFFFFFFFu) fb->gpu_newer = 1;
    bn = 0; nbox = 0;
}
/* GPU blending for the usual GS blend modes (a speed-up). The GS computes
 * ((A-B)*C>>7)+D with A,B,D in {Cs, Cd, 0} and C in {As, Ad, FIX}. The shader works out
 * the Cs part; the GPU's blender adds (or subtracts) Cd times 0, 1, f or 1-f, f = C/128.
 * Because the GPU does the blending, triangles that overlap can share one draw call.
 * Not exact to the last bit: the Cd part is rounded by the GPU, not truncated as on
 * the PS2, so colours can differ by 1 in 255 (not visible). f is capped at 1.0 for the
 * GPU part. Modes this can't do (C = Ad, no clamping, per-pixel enable, 16-bit frame
 * buffers) keep using the exact shader path. DDRX_HWBLEND=0 turns this off. */
static void hw_blend_mode(BKey *k) {
    k->hwb = 0; k->hwdst = GL_ZERO;
    static int on = -1; if (on < 0) { const char *e = RT_ENV("DDRX_HWBLEND"); on = !(e && e[0] == '0'); }
    if (!on || !k->abe || !k->colclamp || k->pabe || k->fb16 || k->abcd[2] == 1) return;
    int A = k->abcd[0], B = k->abcd[1], D = k->abcd[3];
    if (A == 3 || B == 3 || D == 3) return;
    if (k->fbmsk && k->fbmsk != 0xFFFFFFFFu && k->fbmsk != 0xFF000000u) return;   /* bit masks: shader path */
    int acd = A == 1, bcd = B == 1, dcd = D == 1;
    if (acd && bcd) acd = bcd = 0;                        /* (Cd - Cd) * f = 0 */
    int sneg = B == 0 && A != 0 && D != 0;                /* source part is -Cs*f: always <= 0 */
    int dneg = 0; GLenum df;
    if (!acd && !bcd) df = dcd ? GL_ONE : GL_ZERO;
    else if (acd && !dcd) df = GL_SRC1_ALPHA;
    else if (bcd && dcd) df = GL_ONE_MINUS_SRC1_ALPHA;
    else if (bcd && !dcd) { df = GL_SRC1_ALPHA; dneg = 1; }
    else return;                                          /* Cd*(f+1): not possible */
    if (sneg && dneg) return;
    k->hwb = sneg ? 2 : dneg ? 3 : 1; k->hwdst = (int)df;
}
/* queue a primitive: if its drawing state differs from the queued batch's, that batch is drawn first */
static void hw_prim(GV *vs, int n, u32 zfirst, int zflat) {
    const DState *d = &DS;
    (void)zfirst;
    if (d->ztst == 0 && d->zte) return;                                 /* NEVER */
    st_prim++; ls_prim++;
    BKey k; memset(&k, 0, sizeof k);
    k.fb = rt_get(d->fbp, d->fbw, d->fpsm, 0);
    /* a draw that neither tests (ALWAYS) nor writes depth doesn't need the depth buffer: skip
     * it, so it isn't re-sent from memory first (the intro video overwrote it every frame) */
    k.zb = d->zte && !(d->ztst == 1 && d->zmsk) ? rt_get(d->zbp, d->fbw, d->zpsm, 1) : 0;
    if (d->sy1 + 1 > k.fb->hused) k.fb->hused = d->sy1 + 1 > k.fb->h ? k.fb->h : d->sy1 + 1;
    if (k.zb && d->sy1 + 1 > k.zb->hused) k.zb->hused = d->sy1 + 1 > k.zb->h ? k.zb->h : d->sy1 + 1;
    u64 ofs = R[0x18 + d->ctx];
    k.sc[0] = d->sx0; k.sc[1] = d->sy0; k.sc[2] = d->sx1; k.sc[3] = d->sy1;
    k.ofx = (float)F(ofs, 0, 16); k.ofy = (float)F(ofs, 32, 16);
    k.iip = (d->prim >> 3) & 1; k.tme = d->tme;
    if (d->tme) {
        k.fst = d->fst; k.tfx = d->tfx; k.tcc = d->tcc; k.wms = d->wms; k.wmt = d->wmt;
        k.region[0] = d->minu; k.region[1] = d->maxu; k.region[2] = d->minv; k.region[3] = d->maxv; k.tw = d->tw; k.th = d->th;
        RT *src = 0;
        for (int i = 0; i < NRT; i++) {
            RT *r = &rts[i];
            if (!r->used || r->depth || (d->tpsm != CT32 && d->tpsm != CT24 && d->tpsm != CT16 && d->tpsm != CT16S)) continue;
            if (fam(r->psm) != fam(d->tpsm) || r->bw != d->tbw) continue;
            u32 rowblocks = r->bw * 32 / (fam(r->psm) == 16 ? 2 : 1);   /* blocks per page row */
            if (d->tbp >= r->bp && d->tbp < r->bp + rt_blocks(r) && (d->tbp - r->bp) % rowblocks == 0) { src = r; break; }
        }
        if (src && src == k.fb && !glTextureBarrier) src = 0;
        if (src) {
            u32 rowblocks = src->bw * 32 / (fam(src->psm) == 16 ? 2 : 1);
            k.texoff_y = (float)((d->tbp - src->bp) / rowblocks * (fam(src->psm) == 16 ? 64 : 32));
            if (src->stale) { hw_flush(); rt_upload(src); }
            k.tex = src->tex; k.texrt = 1;
        } else { k.tex = tex_get(); if (tex_last && tex_last->vid) { k.vid = 1; k.vw = tex_last->vw; k.vh = tex_last->vh; } }
    }
    k.ate = d->ate && d->atst != 1; k.atst = d->atst; k.aref = d->aref; k.afail = d->afail;
    k.abe = d->abe; k.abcd[0] = d->A; k.abcd[1] = d->B; k.abcd[2] = d->C; k.abcd[3] = d->D; k.fix = d->fix;
    k.pabe = d->pabe; k.colclamp = d->colclamp; k.fba = d->fba;
    k.fb16 = fam(d->fpsm) == 16;
    u32 fbmsk = d->fbmsk; if (k.fb16) fbmsk = 0;                        /* 16-bit masks: not modelled */
    if (d->fpsm == CT24) fbmsk |= 0xFF000000u;
    k.fbmsk = fbmsk;
    hw_blend_mode(&k);
    int amask_only = k.hwb && fbmsk == 0xFF000000u;          /* alpha write masked: done with the colour mask */
    k.dread = ((d->abe && !k.hwb) || (fbmsk && fbmsk != 0xFFFFFFFFu && !amask_only) || (k.texrt && k.tex == k.fb->tex)) && glTextureBarrier;
    k.ztst = d->ztst; k.zmsk = d->zmsk;
    /* this primitive's pixel box (GS pixels, clipped to the scissor) */
    int bx0 = 1 << 30, by0 = 1 << 30, bx1 = -(1 << 30), by1 = -(1 << 30);
    for (int i = 0; i < n; i++) {
        int x = (int)((vs[i].x - k.ofx) / 16.0f), y = (int)((vs[i].y - k.ofy) / 16.0f);
        if (x < bx0) bx0 = x; if (x > bx1) bx1 = x; if (y < by0) by0 = y; if (y > by1) by1 = y;
    }
    bx0 -= 1; by0 -= 1; bx1 += 1; by1 += 1;
    if (bx0 < k.sc[0]) bx0 = k.sc[0]; if (by0 < k.sc[1]) by0 = k.sc[1]; if (bx1 > k.sc[2]) bx1 = k.sc[2]; if (by1 > k.sc[3]) by1 = k.sc[3];
    int join = bn && !memcmp(&k, &bkey, sizeof k) && bn + n <= (int)(sizeof vbuf / sizeof vbuf[0]);
    if (join && k.dread) {
        if (nbox >= 128) join = 0;
        for (int i = 0; i < nbox && join; i++)
            if (bx0 <= bbox[i][2] && bbox[i][0] <= bx1 && by0 <= bbox[i][3] && bbox[i][1] <= by1) join = 0;
    }
    if (bn && !join) hw_flush();
    bkey = k;
    float half_dy = 0;
    if (h120_target(k.fb) && d->tme) half_dy = mv_prim(d, vs, n);
    for (int i = 0; i < n; i++) {
        vbuf[bn + i] = vs[i];
        vbuf[bn + i].zf = zflat ? 1.0f : 0.0f;
        vbuf[bn + i].half_dy = half_dy;
    }
    bn += n;
    if (k.dread) { bbox[nbox][0] = bx0; bbox[nbox][1] = by0; bbox[nbox][2] = bx1; bbox[nbox][3] = by1; nbox++; }
}

/* the three primitive kinds as GPU triangles (a sprite becomes two) */
static void hw_sprite(Vtx *a, Vtx *b) {
    const DState *d = &DS;
    u32 col = b->rgba, z = b->z;
    Vtx c0 = *a, c1 = *b, c2 = *a, c3 = *b;
    /* corners: (a.x,a.y) (b.x,a.y) (a.x,b.y) (b.x,b.y) with matching texture coordinates */
    c1.x = b->x; c1.y = a->y; c1.u = b->u; c1.v = a->v; c1.s = b->s; c1.t = a->t;
    c2.x = a->x; c2.y = b->y; c2.u = a->u; c2.v = b->v; c2.s = a->s; c2.t = b->t;
    c0.q = c1.q = c2.q = c3.q = b->q;
    GV v[6] = { gv(&c0, col, z, d->zpsm), gv(&c1, col, z, d->zpsm), gv(&c2, col, z, d->zpsm), gv(&c1, col, z, d->zpsm), gv(&c3, col, z, d->zpsm), gv(&c2, col, z, d->zpsm) };
    hw_prim(v, 6, z, 1);
}
/* OpenGL renderer: one triangle */
static void hw_tri(Vtx *v0, Vtx *v1, Vtx *v2) {
    const DState *d = &DS;
    GV v[3] = { gv(v0, v0->rgba, v0->z, d->zpsm), gv(v1, v1->rgba, v1->z, d->zpsm), gv(v2, v2->rgba, v2->z, d->zpsm) };
    if (!((d->prim >> 3) & 1)) for (int i = 0; i < 3; i++) { v[i].r = (float)(v2->rgba & 255); v[i].g = (float)((v2->rgba >> 8) & 255); v[i].b = (float)((v2->rgba >> 16) & 255); v[i].a = (float)(v2->rgba >> 24); }
    int zflat = v0->z == v1->z && v1->z == v2->z;
    hw_prim(v, 3, v0->z, zflat);
}
static void hw_line(Vtx *a, Vtx *b) {            /* a 1-pixel wide quad */
    Vtx a2 = *a, b2 = *b;
    int dx = (int)b->x - (int)a->x, dy = (int)b->y - (int)a->y;
    if ((dx < 0 ? -dx : dx) >= (dy < 0 ? -dy : dy)) { a2.y += 16; b2.y += 16; } else { a2.x += 16; b2.x += 16; }
    const DState *d = &DS;
    GV v[6] = { gv(a, b->rgba, b->z, d->zpsm), gv(b, b->rgba, b->z, d->zpsm), gv(&a2, b->rgba, b->z, d->zpsm),
                gv(b, b->rgba, b->z, d->zpsm), gv(&b2, b->rgba, b->z, d->zpsm), gv(&a2, b->rgba, b->z, d->zpsm) };
    hw_prim(v, 6, b->z, 1);
}

/* ------------------------------------------------------------ showing the picture */
int plat_gl_begin_present(int *w, int *h); void plat_gl_end_present(void);
/* read the shown picture back from the GPU (test screenshots and F12 captures only) */
static u32 *hw_read_display(u32 fbp, u32 fbw, u32 psm, u32 dbx, u32 dby, u32 w, u32 h, u32 *pic) {
    /* for frame dumps: the shown picture at 1x */
    hw_flush();
    RT *r = 0; for (int i = 0; i < NRT; i++) if (rts[i].used && !rts[i].depth && rts[i].bp == fbp && rts[i].bw == fbw) r = &rts[i];
    if (!r) return 0;
    rt_readback(r); r->gpu_newer = 0;
    for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) {
        u32 c = rd(fbp, fbw, psm == 2 || psm == 0xA ? psm : psm == 1 ? CT24 : CT32, x + dbx, y + dby);
        if (psm == 2 || psm == 0xA) c = c16to32(c, 0, 0);
        pic[y * w + x] = c | 0xFF000000;
    }
    r->gpu_newer = 1;            /* keep using the GPU copy */
    return pic;
}
typedef struct { int vx, vy, dw, dh, wh; } GlElCtx;      /* where the picture sits in the window */
static void gl_el_box(void *p, int x, int y, int w, int h, u32 col) {   /* game 640x448 -> window pixels */
    GlElCtx *c = p;
    int x0 = c->vx + x * c->dw / 640, x1 = c->vx + (x + w) * c->dw / 640, y0 = c->vy + y * c->dh / 448, y1 = c->vy + (y + h) * c->dh / 448;
    if (x1 <= x0 || y1 <= y0) return;
    glScissor(x0, c->wh - y1, x1 - x0, y1 - y0);
    glClearColor(((col >> 16) & 255) / 255.0f, ((col >> 8) & 255) / 255.0f, (col & 255) / 255.0f, 1); glClear(GL_COLOR_BUFFER_BIT);
}
typedef struct { int wh, u; } GlBoxCtx;
static void gl_box(void *p, int x, int y, int w, int h, int white) {   /* window pixels; GL counts y from the bottom */
    GlBoxCtx *c = p; int m = c->u * 2;                                   /* a small margin from the corner */
    glScissor(m + x * c->u, c->wh - m - (y + h) * c->u, w * c->u, h * c->u);
    glClearColor(white ? 1.0f : 0.0f, white ? 1.0f : 0.0f, white ? 1.0f : 0.0f, 1); glClear(GL_COLOR_BUFFER_BIT);
}
/* show the frame: scale the displayed part of the PS2's frame buffer to the window, draw the FPS / EARLY-LATE / wheel messages on top, swap */
static int hw_present_(u32 fbp, u32 fbw, u32 psm, u32 dbx, u32 dby, u32 w, u32 h, GLuint use_tex);
/* 120 fps arrows: the shadow of the picture being shown, kept at the V-blank. (DDR X copies
 * its next picture into the shown buffer right after the V-blank, so by the half-way point
 * the buffer's own shadow is already the next one's.) */
static GLuint hz_tex, hz_fbo; static int hz_w, hz_h, hz_ok;
/* 120 fps arrows: copy the shown buffer's shadow into hz_tex (called at the V-blank, before the picture is shown) */
static void h120_keep(u32 fbp, u32 fbw) {
    hz_ok = 0;
    if (!h120_live) return;
    hw_flush();
    RT *r = 0; for (int i = 0; i < NRT; i++) if (rts[i].used && !rts[i].depth && rts[i].bp == fbp && rts[i].bw == fbw) r = &rts[i];
    if (!r || !r->sfbo || !r->sh_ok || r->stale) return;
    if (!hz_fbo || hz_w != r->w * S || hz_h != r->h * S) {
        if (!hz_fbo) { glGenTextures(1, &hz_tex); glGenFramebuffers(1, &hz_fbo); }
        hz_w = r->w * S; hz_h = r->h * S;
        glBindTexture(GL_TEXTURE_2D, hz_tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, hz_w, hz_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, hz_fbo); glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, hz_tex, 0);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, r->sfbo); glBindFramebuffer(GL_DRAW_FRAMEBUFFER, hz_fbo);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, hz_w, hz_h, 0, 0, hz_w, hz_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    hz_ok = 1;
}
/* show a frame buffer in the window (the picture at a V-blank); also keeps the 120 fps shadow of it */
static int hw_present(u32 fbp, u32 fbw, u32 psm, u32 dbx, u32 dby, u32 w, u32 h) {
    if (h120_disp[0] != fbp) { h120_disp[1] = h120_disp[0]; h120_disp[0] = fbp; }   /* (120 fps arrows: the buffers that get shown) */
    h120_keep(fbp, fbw);
    return hw_present_(fbp, fbw, psm, dbx, dby, w, h, 0);
}
/* 120 fps arrows: half way to the next V-blank, show the shadow kept at the V-blank (gs.c
 * rt_gs_half). 0 if there is none to show. */
static int hw_present_half(u32 fbp, u32 fbw, u32 psm, u32 dbx, u32 dby, u32 w, u32 h) {
    RT *r = 0; for (int i = 0; i < NRT; i++) if (rts[i].used && !rts[i].depth && rts[i].bp == fbp && rts[i].bw == fbw) r = &rts[i];
    if (!hz_ok || !r || r->w * S != hz_w || r->h * S != hz_h) return 0;
    hz_ok = 0;
    return hw_present_(fbp, fbw, psm, dbx, dby, w, h, hz_tex);
}
/* the showing itself: the buffer's picture (or use_tex, the kept in-between one) scaled into the window, then the overlays (EARLY/LATE, wheel name, FPS) */
static int hw_present_(u32 fbp, u32 fbw, u32 psm, u32 dbx, u32 dby, u32 w, u32 h, GLuint use_tex) {
    { static int k; if (RT_ENV("DDRX_GLSTAT") && ++k % 60 == 0) { fprintf(stderr, "[glstat] per 60 frames: draws %u, prims %u, new targets %u, uploads %u, read-backs %u, texture decodes %u\n", st_draw, st_prim, st_new, st_up, st_rb, st_dec); st_draw = st_prim = st_new = st_up = st_rb = st_dec = 0; } }
    int ww, wh;
    hw_flush();
    double p0 = rt_prof_now();
    if (!plat_gl_begin_present(&ww, &wh)) return 1;          /* no window (tests): nothing to show */
    RT *r = 0; for (int i = 0; i < NRT; i++) if (rts[i].used && !rts[i].depth && rts[i].bp == fbp && rts[i].bw == fbw) r = &rts[i];
    if (!r) r = rt_get(fbp, fbw, psm == 1 ? CT24 : psm, 0);
    if (r->stale) rt_upload(r);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST);
    glViewport(0, 0, ww, wh); glClearColor(0, 0, 0, 1); glClear(GL_COLOR_BUFFER_BIT);
    int dw = ww, dh = wh; if (ww * 3 > wh * 4) dw = wh * 4 / 3; else dh = ww * 3 / 4;
    glViewport((ww - dw) / 2, (wh - dh) / 2, dw, dh);
    glUseProgram(prog_show);
    float tw = (float)(r->w * S), th = (float)(r->h * S);
    glUniform4f(glGetUniformLocation(prog_show, "u_src"), dbx * S / tw, dby * S / th, (dbx + w) * S / tw, (dby + h) * S / th);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, use_tex ? use_tex : r->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glUniform1i(glGetUniformLocation(prog_show, "u_tex"), 0);
    glBindVertexArray(vao);
    glDrawArrays(5 /* GL_TRIANGLE_STRIP */, 0, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    if (rt_opt_earlylate) {                               /* EARLY / LATE near the judgment (gs.c el_boxes) */
        GlElCtx ec = { (ww - dw) / 2, (wh - dh) / 2, dw, dh, wh };
        glViewport(0, 0, ww, wh); glEnable(GL_SCISSOR_TEST); el_boxes(gl_el_box, &ec); glDisable(GL_SCISSOR_TEST);
    }
    { extern u64 rt_vblank_count, rt_wheel_shown_until;   /* which song wheel, after F2 / F3, or Find a song's note (gs.c wheel_boxes) */
      extern const char *rt_wheel_note(void);
      if (rt_vblank_count < rt_wheel_shown_until || rt_wheel_note()) {   /* (the note: before, only drawn here while the wheel name was up) */ GlElCtx wc = { (ww - dw) / 2, (wh - dh) / 2, dw, dh, wh };
          glViewport(0, 0, ww, wh); glEnable(GL_SCISSOR_TEST); wheel_boxes(gl_el_box, &wc); glDisable(GL_SCISSOR_TEST); } }
    { extern u64 rt_vblank_count, rt_stats_until;         /* timing breakdown after a song (gs.c stats_boxes) */
      if (rt_vblank_count < rt_stats_until) { GlElCtx sc = { (ww - dw) / 2, (wh - dh) / 2, dw, dh, wh };
          glViewport(0, 0, ww, wh); glEnable(GL_SCISSOR_TEST); stats_boxes(gl_el_box, &sc); glDisable(GL_SCISSOR_TEST); } }
    if (rt_cal_flash_on()) { GlElCtx cc = { (ww - dw) / 2, (wh - dh) / 2, dw, dh, wh };   /* the phone test's flash (gs.c cal_boxes) */
        glViewport(0, 0, ww, wh); glEnable(GL_SCISSOR_TEST); cal_boxes(gl_el_box, &cc); glDisable(GL_SCISSOR_TEST); }
    if (fps_overlay_on()) {                               /* frame rate, top left of the window (gs.c fps_boxes) */
        GlBoxCtx bc = { wh, wh >= 900 ? 4 : wh >= 600 ? 3 : 2 };
        glViewport(0, 0, ww, wh); glEnable(GL_SCISSOR_TEST); fps_boxes(gl_box, &bc); glDisable(GL_SCISSOR_TEST);
    }
    gpu_time_mark();
    plat_gl_end_present();
    rt_prof[5] += rt_prof_now() - p0;
    return 1;
}

/* debug counter for the log */
u32 ls_reuse_(void) { return ls_reuse; }
