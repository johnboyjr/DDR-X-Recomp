/* DDR X recomp runtime - the disc. Reads the player's own ISO (path given on the
 * command line) and answers the game's CD/DVD RPCs (libcdvd <-> cdvdfsv on the IOP).
 * Server ids, as handled in rt_cdvd_rpc below: 0x80000592 init, 0x80000593 S-commands
 * (get error, media mode), 0x80000595 N-commands (1 = read sectors, 14 = disk ready),
 * 0x80000597 file search, 0x8000059C disk ready. Anything else is logged as TODO.
 * Also here: the selected song wheel's sectors are laid over the disc's (wheels.c), and
 * the game's "load a whole file" helper, which loads the Options / Information / Workout
 * overlays. The disc image is only ever read.
 * Instead of an ISO the second argument can be the folder install.py made from one (the
 * disc's files as ordinary files plus disc.idx, the list of where each sat on the disc -
 * format in songtools/discfolder.py): sectors are then read out of those files. */
#define _FILE_OFFSET_BITS 64
#include "rt.h"
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#ifdef _WIN32
#define fseeko _fseeki64
#define off_t long long
#define strncasecmp _strnicmp
#else
#include <strings.h>
#endif

extern int rt_verbose;
static FILE *iso;

/* ---- an installed disc folder (install.py): pieces of the disc, each a run of bytes in a file */
typedef struct { u32 lsn; u32 bytes; u32 off; FILE *f; char *name; } Piece;
static Piece *pieces; static int npieces;              /* sorted by first sector; none = reading an ISO */
static char folder_root[1024];
static u32 folder_total;                               /* sectors on the disc the folder was made from */
static int piece_cmp(const void *a, const void *b) { u32 x = ((const Piece *)a)->lsn, y = ((const Piece *)b)->lsn; return x < y ? -1 : x > y; }
/* read disc.idx in the folder; 1 if it is an installed disc */
static int folder_open(const char *path) {
    char p[1100]; size_t n = strlen(path);
    while (n && (path[n - 1] == '/' || path[n - 1] == '\\')) n--;
    if (n >= 9 && !strncasecmp(path + n - 8, "disc.idx", 8) && (path[n - 9] == '/' || path[n - 9] == '\\')) n -= 9;   /* (the list itself was given) */
    if (n >= sizeof folder_root) return 0;
    snprintf(p, sizeof p, "%.*s/disc.idx", (int)n, path);
    FILE *f = fopen(p, "rb"); if (!f) return 0;
    char line[1400]; int cap = 0;
    if (!fgets(line, sizeof line, f) || strncmp(line, "DDRXDISC1", 9)) { fclose(f); fprintf(stderr, "[cd] %s is not a disc list made by install.py\n", p); exit(1); }
    memcpy(folder_root, path, n); folder_root[n] = 0;
    while (fgets(line, sizeof line, f)) {
        unsigned lsn, bytes, off; int at = 0;
        if (!strncmp(line, "total ", 6)) { folder_total = (u32)strtoul(line + 6, 0, 10); continue; }
        if (line[0] == '#' || sscanf(line, "%u\t%u\t%u\t%n", &lsn, &bytes, &off, &at) < 3 || !at) continue;   /* notes, "total N" */
        char *nm = line + at; size_t l = strlen(nm); while (l && (nm[l - 1] == '\n' || nm[l - 1] == '\r')) nm[--l] = 0;
        if (!l || !bytes) continue;
        if (npieces == cap) { cap = cap ? cap * 2 : 64; pieces = realloc(pieces, cap * sizeof *pieces); if (!pieces) { fprintf(stderr, "[cd] out of memory\n"); exit(1); } }
        Piece *q = &pieces[npieces++]; q->lsn = lsn; q->bytes = bytes; q->off = off; q->f = 0;
        q->name = malloc(l + 1); memcpy(q->name, nm, l + 1);
    }
    fclose(f);
    if (!npieces) { fprintf(stderr, "[cd] %s lists no files - run install.bat again\n", p); exit(1); }
    qsort(pieces, npieces, sizeof *pieces, piece_cmp);
    for (int i = 0; i < npieces; i++) {                 /* open them all now: a missing file is found at the start, not mid-song */
        for (int k = 0; k < i; k++) if (!strcmp(pieces[k].name, pieces[i].name)) { pieces[i].f = pieces[k].f; break; }
        if (pieces[i].f) continue;
        snprintf(p, sizeof p, "%s/%s", folder_root, pieces[i].name);
        pieces[i].f = fopen(p, "rb");
        if (!pieces[i].f) { fprintf(stderr, "[cd] the installed disc is missing %s - run install.bat again\n", p); exit(1); }
        setvbuf(pieces[i].f, 0, _IONBF, 0);             /* whole sectors are read straight into the caller's buffer */
    }
    fprintf(stderr, "[cd] installed disc folder %s (%d files)\n", folder_root, npieces);
    return 1;
}
/* sectors out of the installed files; what no file covers (gaps, files left out) is zeros. 1 if any of it came from a file. */
static int folder_read(u32 lsn, u32 count, u8 *dst) {
    static int last;                                    /* the piece the last read was in (the next is nearly always the same) */
    u64 a = (u64)lsn * 2048, b = a + (u64)count * 2048; int any = 0;
    memset(dst, 0, (size_t)count * 2048);
    int i = last;
    if (!(pieces[i].lsn <= lsn && (i + 1 == npieces || pieces[i + 1].lsn > lsn))) {
        int lo = 0, hi = npieces - 1; i = 0;
        while (lo <= hi) { int m = (lo + hi) / 2; if (pieces[m].lsn <= lsn) { i = m; lo = m + 1; } else hi = m - 1; }
    }
    last = i;
    for (; i < npieces && (u64)pieces[i].lsn * 2048 < b; i++) {
        u64 s = (u64)pieces[i].lsn * 2048, e = s + pieces[i].bytes, lo = a > s ? a : s, hi = b < e ? b : e;
        if (lo >= hi) continue;
        fseeko(pieces[i].f, (long long)(pieces[i].off + (lo - s)), SEEK_SET);
        if (fread(dst + (lo - a), 1, (size_t)(hi - lo), pieces[i].f) == (size_t)(hi - lo)) any = 1;
    }
    return any;
}

/* open the player's disc: the folder install.py made, or a disc image - checked to be an ISO ("CD001" at sector 16) */
void rt_cdvd_open(const char *path) {
    if (folder_open(path)) {
        u8 pvd[2048]; folder_read(16, 1, pvd);
        if (memcmp(pvd + 1, "CD001", 5)) { fprintf(stderr, "[cd] the installed disc in %s is damaged - run install.bat again\n", path); exit(1); }
        return;
    }
    iso = fopen(path, "rb");
    if (!iso) { fprintf(stderr, "[cd] can't open disc image %s\n", path); exit(1); }
    char id[6] = {0}; fseeko(iso, 16 * 2048 + 1, SEEK_SET);
    if (fread(id, 1, 5, iso) != 5 || memcmp(id, "CD001", 5)) { fprintf(stderr, "[cd] %s is not an ISO9660 image\n", path); exit(1); }
    fprintf(stderr, "[cd] disc image %s\n", path);
}
double rt_cd_time;                                      /* seconds spent reading the disc image (stall log) */
/* read whole 2048-byte sectors; returns 0 if the disc image is too short and no song wheel filled them in */
int rt_cdvd_read(u32 lsn, u32 count, u8 *dst) {
    double p0 = rt_prof_now();
    size_t got;
    if (pieces) got = folder_read(lsn, count, dst) || (u64)lsn + count <= folder_total ? count : 0;   /* (installed folder: only a read past the disc's end that hit no file fails, as with an ISO) */
    else { fseeko(iso, (long long)lsn * 2048, SEEK_SET); got = fread(dst, 2048, count, iso); }
    int ok = got == count;
    /* extra song wheels (wheels.c): the selected wheel's sectors replace the disc's; its
     * music can sit past the end of the disc, where the disc itself has nothing */
    { extern int rt_wheel_overlay(u32, u32, u8 *);
      if (!ok) memset(dst + got * 2048, 0, (size_t)(count - got) * 2048);
      if (rt_wheel_overlay(lsn, count, dst)) ok = 1; }
    rt_cd_time += rt_prof_now() - p0;
    return ok;
}

/* ---- ISO9660 path lookup: "\\DATA\\SOUND.DAT;1" -> lsn, size */
/* one directory: find an entry by name (case and the ";1" version ending don't matter); gives its first sector, size and whether it is a folder */
static int find_in_dir(u32 lba, u32 size, const char *name, int nlen, u32 *olba, u32 *osize, int *isdir) {
    u8 *d = malloc((size + 2047) & ~2047u);   /* whole sectors */
    if (!d) return 0;
    if (!rt_cdvd_read(lba, (size + 2047) / 2048, d)) { free(d); return 0; }
    for (u32 i = 0; i < size; ) {
        u8 l = d[i];
        if (!l) { i = (i / 2048 + 1) * 2048; continue; }
        u8 nl = d[i + 32]; const char *en = (const char *)d + i + 33;
        int el = nl; for (int k = 0; k < nl; k++) if (en[k] == ';') { el = k; break; }
        int cl = nlen; for (int k = 0; k < nlen; k++) if (name[k] == ';') { cl = k; break; }
        if (el == cl && !strncasecmp(en, name, cl)) {
            memcpy(olba, d + i + 2, 4); memcpy(osize, d + i + 10, 4); *isdir = d[i + 25] & 2;
            free(d); return 1;
        }
        i += l;
    }
    free(d); return 0;
}
/* walk a path from the root directory, one name at a time */
int rt_cdvd_find(const char *path, u32 *lsn, u32 *size) {
    u8 pvd[2048]; if (!rt_cdvd_read(16, 1, pvd)) return 0;   /* sector 16: the volume descriptor, root directory record at +156 */
    u32 lba, sz; int dir = 1; memcpy(&lba, pvd + 156 + 2, 4); memcpy(&sz, pvd + 156 + 10, 4);
    const char *p = path;
    if (!strncmp(p, "cdrom0:", 7)) p += 7;
    while (*p) {
        while (*p == '\\' || *p == '/') p++;
        if (!*p) break;
        const char *e = p; while (*e && *e != '\\' && *e != '/') e++;
        if (!dir || !find_in_dir(lba, sz, p, e - p, &lba, &sz, &dir)) return 0;
        p = e;
    }
    *lsn = lba; *size = sz; return 1;
}

/* ---- overrides.txt 0x100B10: the game's "load a whole file" helper (a0 = path, a1 = EE
 * buffer; returns the size, or a negative number). The game's own version goes through
 * the IOP file service (open / lseek / read / close), which this runtime doesn't have; the
 * only caller (0x1BEF00) loads the overlays cdrom0:\DATA00-02.BIN, so read the disc here. */
void hle_loadfile(Ctx *c) {
    char path[128]; u32 a = (u32)c->r[4], buf = (u32)c->r[5], lsn, size;
    int i = 0; for (; i < 127; i++) { path[i] = (char)MR8(a + i); if (!path[i]) break; } path[i] = 0;
    if (!rt_cdvd_find(path, &lsn, &size) || !size) { fprintf(stderr, "[cd] load file %s: not found\n", path); c->r[2] = (u64)(s64)-1; return; }
    u32 n = (size + 2047) / 2048; u8 *d = malloc((size_t)n * 2048);
    if (!d || !rt_cdvd_read(lsn, n, d)) { free(d); c->r[2] = (u64)(s64)-1; return; }
    for (u32 k = 0; k < size; k++) MW8(buf + k, d[k]);
    free(d);
    fprintf(stderr, "[cd] loaded %s (%u bytes) to %08X\n", path, size, buf);
    c->r[2] = (u64)(s64)(s32)size;
}

/* ---- RPC handlers */
/* log a call's numbers (the first 200, only with DDRX_VERBOSE) */
static void logcall(const char *what, u32 sid, int fno, u8 *in, int insz, int outsz) {
    static int n; if (n++ > 200 || !rt_verbose) return;
    fprintf(stderr, "[cd] %s %08X fn %d in %d out %d :", what, sid, fno, insz, outsz);
    for (int i = 0; i < insz && i < 48; i += 4) { u32 v; memcpy(&v, in + i, 4); fprintf(stderr, " %08X", v); }
    fputc('\n', stderr);
}
/* put a 32-bit answer into the reply, if the reply buffer is big enough */
static void put32(u8 *out, int outsz, int off, u32 v) { if (off + 4 <= outsz) memcpy(out + off, &v, 4); }

/* answer one CD/DVD call from the game: sid = which service, fno = which function, in / out = the call's data. Returns the reply size. */
int rt_cdvd_rpc(u32 sid, int fno, u8 *in, int insz, u8 *out, int outsz) {
    memset(out, 0, outsz);
    switch (sid) {
    case 0x80000592:                                   /* init: word 3 = 0xFF means "ready" */
        logcall("init", sid, fno, in, insz, outsz);
        put32(out, outsz, 12, 0xFF);
        return outsz;
    }
    if (sid == 0x80000597) {                           /* sceCdSearchFile: {sceCdlFILE; u32; char path[256]; EE dest} */
        const char *path = (const char *)in + 36; u32 dest; memcpy(&dest, in + 292, 4);
        u32 lsn = 0, size = 0; int ok = rt_cdvd_find(path, &lsn, &size);
        if (rt_verbose) fprintf(stderr, "[cd] search %s -> %s lsn %u size %u\n", path, ok ? "found" : "MISSING", lsn, size);
        if (ok && dest) {
            MW32(dest, lsn); MW32(dest + 4, size);
            const char *b = strrchr(path, '\\'); b = b ? b + 1 : path;
            for (int i = 0; i < 16; i++) MW8(dest + 8 + i, i < (int)strlen(b) ? b[i] : 0);
            for (int i = 0; i < 8; i++) MW8(dest + 24 + i, 0);
        }
        put32(out, outsz, 0, ok); return outsz;
    }
    if (sid == 0x80000595) {                           /* N-commands */
        u32 a[6] = {0}; memcpy(a, in, insz < 24 ? insz : 24);
        if (fno == 14) {                                /* N-command 0x0E: disk ready. 2 = SCECdComplete. We answered 0 (not
                                                         * ready), so the game waited ~15 frames between movie reads and the
                                                         * intro video played in bursts at ~12 fps */
            put32(out, outsz, 0, 2); return outsz;
        }
        if (fno == 1) {                                 /* sceCdRead: lsn, sectors, EE buffer, mode, info addr, sync addr */
            u32 lsn = a[0], n = a[1], buf = a[2];
            u32 secsz = ((a[3] >> 16) & 0xFF) == 1 ? 2328 : ((a[3] >> 16) & 0xFF) == 2 ? 2340 : 2048;
            static u8 tmp[2048 * 64];
            if (secsz != 2048) fprintf(stderr, "[cd] TODO read with %u-byte sectors\n", secsz);
            for (u32 done = 0; done < n; ) {
                u32 k = n - done > 64 ? 64 : n - done;
                rt_cdvd_read(lsn + done, k, tmp);
                for (u32 i = 0; i < k * 2048; i++) MW8(buf + done * 2048 + i, tmp[i]);
                done += k;
            }
            rt_trace("cd read lsn %u x%u -> %08X", lsn, n, buf);
            { extern u32 rt_input_trigger; extern u64 rt_vblank_count; static long tlo = -1, thi;   /* testing: see iop.c */
              if (tlo < 0) { const char *e = RT_ENV("DDRX_TRIGGER"); tlo = 0; if (e) { tlo = atol(e); const char *d = strchr(e, '-'); thi = d ? atol(d + 1) : tlo; } }
              if (tlo && !rt_input_trigger && lsn >= (u32)tlo && lsn <= (u32)thi) { rt_input_trigger = (u32)rt_vblank_count; fprintf(stderr, "[cd] input trigger at vblank %u\n", rt_input_trigger); } }
            { static int cl = -1; if (cl < 0) cl = RT_ENV("DDRX_CDLOG") != 0;    /* testing: every disc read */
              extern u64 rt_vblank_count; if (cl) fprintf(stderr, "[cd] vblank %u read lsn %u x%u (mode %08X info %08X sync %08X)\n", (unsigned)rt_vblank_count, lsn, n, a[3], a[4], a[5]); }
            static int nlog; if (nlog++ < 30 && rt_verbose) fprintf(stderr, "[cd] read lsn %u x%u -> %08X\n", lsn, n, buf);
            put32(out, outsz, 0, 1); return outsz;
        }
    }
    if (sid == 0x8000059C) {                           /* sceCdDiskReady: 2 = SCECdComplete (ready) */
        put32(out, outsz, 0, 2); return outsz;
    }
    if (sid == 0x80000593) {                           /* S-commands: out word 0 = result */
        switch (fno) {
        case 0x04: put32(out, outsz, 0, 0); return outsz;                                              /* sceCdGetError: none */
        case 0x22: logcall("Mmode", sid, fno, in, insz, outsz); put32(out, outsz, 0, 1); return outsz;   /* sceCdMmode -> ok */
        }
    }
    logcall("TODO", sid, fno, in, insz, outsz);
    return outsz;
}
