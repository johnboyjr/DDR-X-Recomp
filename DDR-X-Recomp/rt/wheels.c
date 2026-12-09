/* DDR X recomp runtime - extra song wheels (converted song packs).
 *
 * A wheel file (wheels/NAME.ddrxwheel, made by songtools/ddrx_wheels.py from a StepMania
 * pack) holds what differs from the player's disc for one set of up to 75 songs: changed
 * disc sectors (charts, banners, title cards, music), changes to the game's program data
 * (song table, file table) and where the two packs the game keeps in memory are. Wheel 0
 * is the game's own songs. The disc image is never written.
 *
 * Selecting a wheel (F2 in the game, DDRX_WHEEL=n at start):
 *   1. the old wheel's memory patches are taken out (stock bytes back), the new ones put in;
 *   2. disc reads go through the new wheel's sectors (cdvd.c asks rt_wheel_overlay);
 *   3. the two packs the game loaded at start-up (charts mdb/csq_all.bin and art
 *      mdb/music_dt.bin; they keep their size) are replaced in memory. They are found by
 *      looking for the current pack's first bytes in memory (measured: 0x190A880 and
 *      0x17C1080 on the tested runs, but they live in the game's heap, so they are searched).
 * File layout: see songtools/ddrx_wheels.py. */
#include "rt.h"
#include "plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#endif
#include <sys/stat.h>                                    /* stat: has a wheel file been rebuilt since it was read (scan) */

/* what is kept per wheel: Run = a stretch of disc sectors held in the wheel file, RamPatch = a change to the game's program data, Blob = one of the packs the game keeps in memory */
#define MAXWHEELS 64
typedef struct { u32 lsn, count; u64 off; } Run;
typedef struct { u32 addr, len; u64 off_new, off_old; } RamPatch;
typedef struct { u32 lsn, len; } Blob;
typedef struct { u32 rec, entry, sector, size, crc; } Video;   /* version 2: a song's own video (see rt_read_movie) */
typedef struct {
    char path[300], name[64];
    FILE *f; u32 nsongs, nruns, nrams, nblobs;
    Run *runs; RamPatch *rams; Blob blobs[4];
    u32 nvideos; Video *videos;
    u8 has[77];                                          /* song slots this wheel fills (the others are hidden) */
    char title[77][96];                                  /* each slot's song title in UTF-8, for Find a song ("" = no song there); wheel 0: the game's own, read at start-up */
    char alt[77][96];                                    /* a second name to search by (version 3: transliteration or folder name; "" = none) */
    u32 key[77]; int haskeys;                            /* version 4: each slot's song key (0 = none), so scores follow songs (sc_follow) */
    long long fsize, ftime;                              /* the file's size and change time when read: scan() re-reads a rebuilt one */
} Wheel;
static Wheel wheels[MAXWHEELS]; static int nwheels = 1, active, scanned;   /* [0] = the game's own songs */
int rt_wheel_request = -1;                               /* platform layer: wheel to switch to (-2 = next) */
/* the wheel in use (0 = the game's own songs); used by rt.c */
int rt_wheel_active(void) { return active; }
/* -1 = the game's own wheel (its own unlocks apply); else 1 if this wheel has a song in that slot */
int rt_wheel_slot(u32 slot) { return !active ? -1 : (slot < 77 && wheels[active].has[slot]); }
/* name and number of wheels, for the on-screen message (gs.c) and the Tab menu (plat_win32.c) */
const char *rt_wheel_name(void) { return active ? wheels[active].name : "DDR X"; }
/* how many wheels there are, counting the game's own */
int rt_wheel_count(void) { return nwheels; }
u64 rt_wheel_shown_until;                                /* gs.c shows the wheel's name until this VBlank */

/* the folder with the .ddrxwheel files: wheels, or DDRX_WHEELS for tests */
static const char *dir_(void) { const char *d = getenv("DDRX_WHEELS"); return d ? d : "wheels"; }

/* Reads a wheel file's tables (not its data): 92-byte header "DDRXWHL1", version, counts and
 * the wheel's name (version 2: then the number of videos, 4 bytes); then per song 64 bytes (slot number first), the sector runs (16 bytes:
 * first sector, count, file offset), the memory changes (24 bytes: address, length, offset of
 * the new bytes, offset of the stock bytes) and up to 4 in-memory packs (8 bytes: sector,
 * length), and in version 2 the videos (20 bytes: song record address, file-table entry
 * address, sector, size, checksum). Returns 0 for anything that isn't a complete wheel file of
 * version 1 or 2. */
static int load_header_(Wheel *w);
static void stock_titles(void);
static int pending, restarting;                          /* (defined with the song select switching further down) */
/* read a wheel file's header (wrapper: reports a bad file once) */
static int load_header(Wheel *w) {
    if (load_header_(w)) return 1;
    free(w->runs); free(w->rams); free(w->videos); w->runs = 0; w->rams = 0; w->videos = 0;   /* a half-read file: give its tables back */
    return 0;
}
/* the reading itself: name, song count, sector list, patches, videos */
static int load_header_(Wheel *w) {
    FILE *f = fopen(w->path, "rb"); if (!f) return 0;
    u8 h[92]; u32 v[5];
    if (fread(h, 1, 92, f) != 92 || memcmp(h, "DDRXWHL1", 8)) { fclose(f); return 0; }
    memcpy(v, h + 8, 20);
    if ((v[0] < 1 || v[0] > 4) || v[4] > 4 || v[2] > 1000000 || v[3] > 100000) { fclose(f); return 0; }   /* version 1 to 4; sane counts (videos can add many short runs) */
    w->nsongs = v[1]; w->nruns = v[2]; w->nrams = v[3]; w->nblobs = v[4];
    memcpy(w->name, h + 28, 63); w->name[63] = 0;
    long head = 92; w->nvideos = 0;
    if (v[0] >= 2) { u8 b[4]; if (fread(b, 1, 4, f) != 4) { fclose(f); return 0; } memcpy(&w->nvideos, b, 4); head = 96;
                     if (w->nvideos > 77) { fclose(f); return 0; } }
    memset(w->has, 0, sizeof w->has);
    memset(w->title, 0, sizeof w->title); memset(w->alt, 0, sizeof w->alt); memset(w->key, 0, sizeof w->key); w->haskeys = 0;
    u16 order[256]; if (w->nsongs > 256) { fclose(f); return 0; }   /* (the slots in file order: version 3's names follow it) */
    for (u32 i = 0; i < w->nsongs; i++) { u8 e[64]; u16 slot; if (fread(e, 1, 64, f) != 64) { fclose(f); return 0; } memcpy(&slot, e, 2); order[i] = slot;
        if (slot < 77) { w->has[slot] = 1; memcpy(w->title[slot], e + 2, 61); w->title[slot][61] = 0; } }   /* (the title, for Find a song: plain ASCII; version 3 replaces it) */
    fseek(f, head + (long)w->nsongs * 64, SEEK_SET);
    w->runs = calloc(w->nruns ? w->nruns : 1, sizeof(Run)); w->rams = calloc(w->nrams ? w->nrams : 1, sizeof(RamPatch));
    for (u32 i = 0; i < w->nruns; i++) { u8 b[16]; if (fread(b, 1, 16, f) != 16) { fclose(f); return 0; } memcpy(&w->runs[i].lsn, b, 4); memcpy(&w->runs[i].count, b + 4, 4); memcpy(&w->runs[i].off, b + 8, 8); }
    for (u32 i = 0; i < w->nrams; i++) { u8 b[24]; if (fread(b, 1, 24, f) != 24) { fclose(f); return 0; } memcpy(&w->rams[i].addr, b, 4); memcpy(&w->rams[i].len, b + 4, 4); memcpy(&w->rams[i].off_new, b + 8, 8); memcpy(&w->rams[i].off_old, b + 16, 8); }
    for (u32 i = 0; i < w->nblobs; i++) { u8 b[8]; if (fread(b, 1, 8, f) != 8) { fclose(f); return 0; } memcpy(&w->blobs[i].lsn, b, 4); memcpy(&w->blobs[i].len, b + 4, 4); }
    w->videos = calloc(w->nvideos ? w->nvideos : 1, sizeof(Video));
    for (u32 i = 0; i < w->nvideos; i++) { u8 b[20]; if (fread(b, 1, 20, f) != 20) { fclose(f); return 0; } memcpy(&w->videos[i], b, 20); }
    if (v[0] >= 3) for (u32 i = 0; i < w->nsongs; i++) {   /* version 3: the real title and a name to search by, UTF-8 */
        u8 b[192]; if (fread(b, 1, 192, f) != 192) { fclose(f); return 0; }
        if (order[i] < 77) { memcpy(w->title[order[i]], b, 95); w->title[order[i]][95] = 0; memcpy(w->alt[order[i]], b + 96, 95); w->alt[order[i]][95] = 0; }
    }
    if (v[0] >= 4) {                                     /* version 4: the song keys */
        for (u32 i = 0; i < w->nsongs; i++) { u32 k; if (fread(&k, 4, 1, f) != 1) { fclose(f); return 0; } if (order[i] < 77) w->key[order[i]] = k; }
        w->haskeys = 1;
    }
    w->f = f;                                            /* kept open: music is read from it while playing */
    return 1;
}
/* looks in the wheels folder; called at start and again whenever a switch is asked for, so a
 * pack converted while the game runs (the song picker) shows up without a restart */
/* a file's size and last-change time (0 if it can't be read) */
static int file_stamp(const char *p, long long *size, long long *time) {
    struct stat st; if (stat(p, &st)) return 0;
    *size = (long long)st.st_size; *time = (long long)st.st_mtime; return 1;
}
/* (the scan itself: new wheel files are added; known ones that changed are read again) */
static void scan(void) {
    static char found[MAXWHEELS][300]; int nf = 0;
    if (!scanned) snprintf(wheels[0].name, sizeof wheels[0].name, "DDR X");
    scanned = 1;
#ifdef _WIN32
    char q[320]; snprintf(q, sizeof q, "%s\\*.ddrxwheel", dir_());
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(q, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { if (nf < MAXWHEELS) snprintf(found[nf++], sizeof found[0], "%s\\%s", dir_(), fd.cFileName); } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
#else
    DIR *d = opendir(dir_());
    if (d) { struct dirent *de;
        while ((de = readdir(d))) { size_t n = strlen(de->d_name);
            if (n > 10 && !strcmp(de->d_name + n - 10, ".ddrxwheel") && nf < MAXWHEELS) snprintf(found[nf++], sizeof found[0], "%s/%s", dir_(), de->d_name); }
        closedir(d); }
#endif
    qsort(found, nf, sizeof found[0], (int (*)(const void *, const void *))strcmp);
    for (int i = 0; i < nf && nwheels < MAXWHEELS; i++) {
        int known = 0; for (int k = 1; k < nwheels; k++) if (!strcmp(wheels[k].path, found[i])) known = k;
        if (known) {                                     /* rebuilt since it was read (the song picker): read it again, same place in the list */
            Wheel *w = &wheels[known]; long long sz, tm;
            if (!file_stamp(w->path, &sz, &tm) || (sz == w->fsize && tm == w->ftime)) continue;
            if (known == active || known == pending) {   /* in use: its tables are being read - left as it is until another wheel is chosen */
                static int told[MAXWHEELS]; if (!told[known]++) fprintf(stderr, "[wheel] %s was rebuilt - it is read again once another wheel is chosen\n", w->name);
                continue;
            }
            Wheel nw; memset(&nw, 0, sizeof nw); snprintf(nw.path, sizeof nw.path, "%s", w->path);
            if (!load_header(&nw)) continue;             /* (still being written: tried again next time) */
            if (w->f) fclose(w->f);                      /* (the old file and tables let go) */
            free(w->runs); free(w->rams); free(w->videos);
            nw.fsize = sz; nw.ftime = tm; *w = nw;
            fprintf(stderr, "[wheel] %d: %s was rebuilt - read again (%u songs)\n", known, w->name, w->nsongs);
            continue;
        }
        Wheel *w = &wheels[nwheels]; memset(w, 0, sizeof *w); snprintf(w->path, sizeof w->path, "%s", found[i]);
        file_stamp(w->path, &w->fsize, &w->ftime);       /* (before reading: a change during it is seen next time) */
        if (load_header(w)) { fprintf(stderr, "[wheel] %d: %s (%u songs)\n", nwheels, w->name, w->nsongs); nwheels++; }
        else fprintf(stderr, "[wheel] can't use %s (not a wheel file of this version, or still being written)\n", w->path);
    }
}

/* ---- disc: sectors of the active wheel replace the disc's (cdvd.c, after its own read) */
int rt_wheel_overlay(u32 lsn, u32 count, u8 *dst) {
    if (!active) return 0;
    Wheel *w = &wheels[active]; int hit = 0;
    int lo = 0, hi = (int)w->nruns - 1, first = (int)w->nruns;        /* first run that ends after lsn */
    while (lo <= hi) { int m = (lo + hi) / 2; if (w->runs[m].lsn + w->runs[m].count > lsn) { first = m; hi = m - 1; } else lo = m + 1; }
    for (int i = first; i < (int)w->nruns && w->runs[i].lsn < lsn + count; i++) {
        Run *r = &w->runs[i];
        u32 a = r->lsn > lsn ? r->lsn : lsn, b = r->lsn + r->count < lsn + count ? r->lsn + r->count : lsn + count;
        if (b <= a) continue;
#ifdef _WIN32
        _fseeki64(w->f, (long long)(r->off + (u64)(a - r->lsn) * 2048), SEEK_SET);
#else
        fseeko(w->f, (off_t)(r->off + (u64)(a - r->lsn) * 2048), SEEK_SET);
#endif
        if (fread(dst + (size_t)(a - lsn) * 2048, 2048, b - a, w->f) == b - a) hit = 1;
    }
    return hit;
}

/* ---- memory */
/* Writes a wheel's program-data changes into the game's memory: stock = 0 the wheel's bytes,
 * stock = 1 the game's original bytes back (both are in the wheel file). Read in pieces of
 * 64 KB, so a change of any length is applied whole (before, only its first 64 KB was). */
static void put_patches(Wheel *w, int stock) {
    static u8 buf[1 << 16];
    for (u32 i = 0; i < w->nrams; i++) {
        RamPatch *p = &w->rams[i];
#ifdef _WIN32
        _fseeki64(w->f, (long long)(stock ? p->off_old : p->off_new), SEEK_SET);
#else
        fseeko(w->f, (off_t)(stock ? p->off_old : p->off_new), SEEK_SET);
#endif
        for (u32 done = 0; done < p->len; ) {
            u32 n = p->len - done > sizeof buf ? (u32)sizeof buf : p->len - done;
            if (fread(buf, 1, n, w->f) != n) { fprintf(stderr, "[wheel] %s: short read of a memory change\n", w->name); break; }
            for (u32 k = 0; k < n; k++) MW8(p->addr + done + k, buf[k]);
            done += n;
        }
    }
}
/* where the game put each of its in-memory packs (found once, then checked again each switch) */
extern int rt_cdvd_read(u32 lsn, u32 count, u8 *dst);
static u32 blob_addr[4];
/* ---- room for the packs. The game loads the two packs once, at start-up, into buffers
 * exactly as big as its file table says (measured: started on a wheel whose chart pack is
 * 4 KB bigger than the disc's, the next thing in memory sat 4 KB further on). A pack that
 * didn't fit its old place on the disc is bigger, so a wheel switched to later could
 * overrun the buffer. (That happened: a 4-song wheel's chart pack grew from 395264 to
 * 399360 bytes, and copying it in wrote past the end - and since it had moved, the next
 * switch couldn't find it in memory either.) So at start-up the file table says each pack
 * is as big as the biggest any wheel has, and the game makes room for that; a wheel that
 * still doesn't fit (added while the game runs) is not switched to. */
static const char *blob_name[2] = { "mdb/csq_all.bin", "mdb/music_dt.bin" };   /* blob 0 = charts, 1 = art (ddrx_wheels.py) */
static u32 blob_entry[2], blob_room[2];                  /* their file table entries (size at +4, place at +8), the room made */
static u32 toc_entry(int i) {                            /* the file table entry named blob_name[i]: its name pointer is at +12 */
    if (blob_entry[i]) return blob_entry[i];
    u8 *ram = rt_ptr(0); if (!ram) return 0;
    size_t n = strlen(blob_name[i]) + 1;
    for (u32 a = 0x00100000u; a + n < 0x00400000u; a++)  /* the name, in the program's data */
        if (!memcmp(ram + a, blob_name[i], n))
            for (u32 b = 0x00100000u; b < 0x00400000u; b += 4) if (MR32(b) == a) return blob_entry[i] = b - 12;
    return 0;
}
static Blob stock_blob(int i) {                          /* where the disc has the pack: the wheels that didn't move it all agree; moved ones lie past the disc's end, so the lowest place */
    Blob b = { 0, 0 };
    for (int k = 1; k < nwheels; k++) if ((u32)i < wheels[k].nblobs && (!b.len || wheels[k].blobs[i].lsn < b.lsn)) b = wheels[k].blobs[i];
    return b;
}
static void make_room(int at_start) {                    /* size the packs in the file table (see "room for the packs") */
    for (int i = 0; i < 2; i++) {
        u32 e = toc_entry(i); if (!e) continue;
        if (at_start) {
            u32 m = MR32(e + 4);
            for (int k = 1; k < nwheels; k++) if ((u32)i < wheels[k].nblobs && wheels[k].blobs[i].len > m) m = wheels[k].blobs[i].len;
            blob_room[i] = m;
            if (m != MR32(e + 4)) fprintf(stderr, "[wheel] room for %s: %u bytes (biggest wheel)\n", blob_name[i], m);
        }
        if (blob_room[i] > MR32(e + 4)) MW32(e + 4, blob_room[i]);
    }
}
/* Where the pack is in the game's memory. There can be more than one copy: the game also
 * reads the chart pack again into a buffer at about 0x400EE0 (measured on Linux, next to
 * the one it loaded at start-up at 0x190A880), so every place that holds the whole old pack
 * gets the new one - not just the first one found. The copies the game makes are as big as
 * the file table says, so after make_room() any wheel's pack fits each of them.
 * Returns how many copies there are (up to 4, their addresses in out). */
/* The quick way: the game keeps a pointer to each pack it loaded in its program data
 * (measured: 0x3F6B30 -> the chart pack, 0x3F6BF0 -> the art pack, both runs; also at
 * 0x9F22E0 / 0x9F22DC). It counts when what it points to looks like a pack: an offset table
 * of 77 entries, the first right after the table, all increasing and inside the room. */
static const u32 blob_ptr[2] = { 0x003F6B30u, 0x003F6BF0u };
/* the pack the game's pointer i points at, if it looks like one (0 if not) */
static u32 pack_at_pointer(int i, u32 room) {
    u32 a = MR32(blob_ptr[i]);
    if (a < 0x00400000u || a + room > 0x02000000u || MR32(a) != 77 * 4) return 0;
    for (u32 k = 1; k < 77; k++) { u32 x = MR32(a + 4 * k); if (x <= MR32(a + 4 * (k - 1)) || x >= room) return 0; }
    return a;
}
/* the slow way: search main memory for every whole copy of the old pack */
static int find_blobs(const u8 *old, u32 n, u32 *out) {
    u8 *base = rt_ptr(0x00400000u); if (!base || n < 16) return 0;
    int k = 0;
    for (u32 a = 0x00400000u; a + n <= 0x02000000u && k < 4; a += 16)
        if (base[a - 0x00400000u] == old[0] && !memcmp(base + (a - 0x00400000u), old, n)) { out[k++] = a; a += n - 16; }
    return k;
}
/* ---- scores: every wheel has its own.
 * The game keeps its whole save in memory at 0x50AC30, byte for byte the card file
 * BASLUS-21767system (measured: 135154 of its 135168 bytes equal right after a song). The
 * scores are two tables there, indexed by song slot (0-76; looked up in 0x1B10C0, the
 * routine that records a new best):
 *   0x50AC40  77 x 104 bytes, per chart (10 charts: single then double, 5 each):
 *             +0x00 score (u32 x10), +0x28 song id (u16), +0x2A and +0x3E two counts
 *             (u16 x10 each), +0x52 grade (u8 x10, 0xFF = no such chart), +0x5C clear lamp
 *   0x50CB88  77 x 64 bytes, the same for the game's second record set (used when a mode
 *             flag is set): +0x18 song id, +0x32 per-chart byte (0xFF = no such chart)
 * together 0x3288 bytes at file offset 0x10. A pack's song sits in a stock song's slot, so
 * without this its scores would land on that stock song.
 * So the tables are swapped: switching wheels puts the old wheel's tables aside and the new
 * wheel's in; each pack keeps its tables in wheels/NAME.scores; and the card only ever gets
 * the game's own scores - when the game reads the save while a pack is selected, the
 * stock tables it read are put aside and the pack's handed to the game instead; when it
 * writes, the pack's tables go to the pack's file and the stock tables to the card.
 * A pack without a scores file starts blank, made the way the game makes a new save
 * (0x1B18E0): everything 0, and 0xFF for each chart its song doesn't have (a chart exists
 * when its rating byte in the song table is not 0 - checked by the game at 0x1B8F30 /
 * 0x1B8E80; ratings at song record +37 + style * 5 + the difficulty's offset from the table
 * at 0x38E3B0 (main) / 0x38E3D0 (second)).
 * Autoplay never changes scores: with the game's demo player pressing the steps it keeps no
 * record (measured: the save area unchanged apart from play counters after a song).
 * Before the first pack is ever used, the memory card folder is also copied once to
 * memcard0_before_wheels.
 * Profiles (PC options menu, Profiles page): the tables also belong to a profile. With one
 * chosen (the "owner": the profile of the side you play - P1's, or P2's when only P2 has one
 * or the ghost is on the P1 side), every wheel's tables, the game's own included, come from
 * and go to profiles\NAME\<wheel>.scores ("DDR X.scores" for the game's own songs), and the
 * card keeps the scores played with no profile, the same way it is kept from the packs'.
 * A new profile starts with no scores. A change of profile is carried out when the song
 * select screen is next set up (restarted for it if it is showing), like a wheel switch. */
#define SC_ADDR 0x50AC40u                                /* the score tables in memory */
#define SC_LEN  0x3288u                                  /* 77 * 104 + 77 * 64 */
#define SC_FILE 0x10                                     /* ... and in the card file */
static u8 *sc_store[MAXWHEELS];                          /* each wheel's tables (the owner profile's) while it isn't selected */
static u8 *card_tab;                                     /* the tables the card has: the game's own songs, no profile */
static int sc_stock_real;                                /* card_tab holds scores read from the card (not just a blank) */
static char sc_owner[32];                                /* the profile whose tables are in use ("" = none) */
static int sc_dirty[MAXWHEELS];                          /* changed since its file was written */
/* the blank tables for the songs now in the game's song table (0x3812D0, 152 bytes each) */
static void sc_blank(u8 *out) {
    memset(out, 0, SC_LEN);
    for (u32 i = 0; i < 77; i++) {
        u32 song = 0x3812D0u + i * 152u;
        for (int ch = 0; ch < 10; ch++) {                /* main table: grade 0xFF for a chart that doesn't exist */
            u32 off = MR32(0x38E3B0u + 4u * (u32)(ch % 5));
            if (!MR8(song + off + (u32)(ch / 5) * 5u + 37u)) out[i * 104u + 0x52 + (u32)ch] = 0xFF;
        }
        for (int ch = 0; ch < 5; ch++) {                 /* second table: single charts only */
            u32 off = MR32(0x38E3D0u + 4u * (u32)ch);
            if (!MR8(song + off + 37u)) out[77u * 104u + i * 64u + 0x32 + (u32)ch] = 0xFF;
        }
    }
}
static void tab_path(const char *owner, int n, char *out, size_t sz) {   /* wheels/NAME.ddrxwheel -> wheels/NAME.scores; with a profile profiles/PROFILE/NAME.scores ("DDR X" for the game's own) */
    if (owner[0]) {
        const char *base = wheels[n].path, *dot;
        for (const char *c = wheels[n].path; *c; c++) if (*c == '/' || *c == '\\') base = c + 1;
        dot = strrchr(base, '.'); int len = n && dot ? (int)(dot - base) : (int)strlen(base);
        if (n) snprintf(out, sz, "profiles/%s/%.*s.scores", owner, len, base); else snprintf(out, sz, "profiles/%s/DDR X.scores", owner);
        return;
    }
    snprintf(out, sz, "%s", wheels[n].path);
    char *dot = strrchr(out, '.'); if (dot && (size_t)(dot - out) + 8 < sz) strcpy(dot, ".scores");
}
/* the scores file of wheel n for the current owner (profile) */
static void sc_path(int n, char *out, size_t sz) { tab_path(sc_owner, n, out, sz); }
/* a scores file: "DDRXSCR1" or "DDRXSCR2", u32 length, the tables; version 2 then 77 u32 song
 * keys - which song each slot's records belong to (the wheel's keys when it was saved; 0 =
 * not known). keys (may be 0) gets them, all 0 for version 1. 1 if read. */
static int tab_read(const char *path, u8 *b, u32 *keys) {
    FILE *f = fopen(path, "rb"); if (!f) return 0;
    char m[8]; u32 len = 0, k[77] = {0};
    int ok = fread(m, 1, 8, f) == 8 && (!memcmp(m, "DDRXSCR1", 8) || !memcmp(m, "DDRXSCR2", 8)) && fread(&len, 4, 1, f) == 1 && len == SC_LEN && fread(b, 1, SC_LEN, f) == SC_LEN;
    if (ok && m[7] == '2') ok = fread(k, 4, 77, f) == 77;
    fclose(f);
    if (ok && keys) memcpy(keys, k, sizeof k);
    return ok;
}
/* a scores file, written whole to "<name>.tmp", then put in place of the old one in one step
 * (plat_replace_file: the old file stays until the new one is complete; before, it was
 * deleted first, so a failed rename lost it). 1 if done. */
static int tab_write(const char *path, const u8 *b, int n) {   /* (n: the wheel - its song keys go with the tables) */
    char t[330]; snprintf(t, sizeof t, "%s.tmp", path);
    FILE *f = fopen(t, "wb"); if (!f) return 0;
    u32 len = SC_LEN, zero[77] = {0}; const u32 *k = n > 0 && n < nwheels ? wheels[n].key : zero;
    int ok = fwrite("DDRXSCR2", 1, 8, f) == 8 && fwrite(&len, 4, 1, f) == 1 && fwrite(b, 1, SC_LEN, f) == SC_LEN && fwrite(k, 4, 77, f) == 77;
    ok = !fclose(f) && ok;
    if (ok) ok = plat_replace_file(t, path);
    if (!ok) remove(t);
    return ok;
}
/* A wheel's scores file was saved with the song keys of that time; the wheel may have been
 * rebuilt since (a pack updated). Every song's records go to the slot its key has now; a slot
 * whose song is new to it starts blank, as a new pack does (sc_blank: call with this wheel's
 * songs in the song table). Before, records simply stayed in their slot, so after a rebuild
 * that moved songs they showed on another song (found by a code review). The converter now
 * keeps songs in their slots anyway (songtools/ddrx_wheels.py, place_songs); this is the
 * safety net, and it does the same for every profile as each one's file is read.
 * Nothing changes when the file has no keys (made before) or the wheel has none. */
static int sc_follow(int n, u8 *b, const u32 *fk) {
    if (n <= 0 || n >= nwheels || !wheels[n].haskeys) return 0;
    Wheel *w = &wheels[n]; int any = 0, moved = 0, blanked = 0;
    for (int s = 0; s < 77; s++) any |= fk[s] != 0;
    if (!any) return 0;
    static u8 nb[SC_LEN]; sc_blank(nb);
    for (int t = 0; t < 77; t++) {
        if (!w->key[t]) { memcpy(nb + t * 104, b + t * 104, 104); memcpy(nb + 77 * 104 + t * 64, b + 77 * 104 + t * 64, 64); continue; }   /* (no song of this wheel there: as it was) */
        int s = 0; while (s < 77 && fk[s] != w->key[t]) s++;
        if (s == 77) { blanked++; continue; }        /* a song new to this slot: blank - also when the slot was empty when saved (key 0): its
                                                          old bytes may be a removed song's (before, that case was left out and the new song kept them) */
        memcpy(nb + t * 104, b + s * 104, 104);              /* its records, whole (both tables) */
        memcpy(nb + 77 * 104 + t * 64, b + 77 * 104 + s * 64, 64);
        moved += s != t;
    }
    if (!moved && !blanked) return 0;
    memcpy(b, nb, SC_LEN);
    fprintf(stderr, "[wheel] %s was rebuilt: scores of %d songs moved with them, %d slots with a new song start blank\n", w->name, moved, blanked);
    return 1;
}
/* read a scores file of wheel n and line its records up with the wheel's songs (sc_follow);
 * 0 if it couldn't be read, 1 if read, 2 if read and records were moved (worth saving) */
static int tab_load(int n, const char *path, u8 *b) {
    u32 fk[77]; if (!tab_read(path, b, fk)) return 0;
    return sc_follow(n, b, fk) ? 2 : 1;
}
static int sc_save(int n) {                              /* a pack's (or a profile's) tables to its file (written whole, then put in place); 0 if that failed */
    if (n < 0 || (n == 0 && !sc_owner[0]) || !sc_store[n]) return 1;
    char p[320]; sc_path(n, p, sizeof p);
    int ok = tab_write(p, sc_store[n], n);
    if (ok) { sc_dirty[n] = 0; fprintf(stderr, "[wheel] scores of %s saved to %s\n", wheels[n].name, p); }
    else fprintf(stderr, "[wheel] SAVE FAILED: couldn't save the scores of %s to %s - the old file was kept\n", wheels[n].name, p);
    return ok;
}
static u8 *sc_get(int n) {                               /* a wheel's tables: kept copy, else its file, else blank for its songs (call with its songs in the song table) */
    if (n == 0 && !sc_owner[0]) { if (!card_tab && (card_tab = malloc(SC_LEN))) sc_blank(card_tab); return card_tab; }   /* no profile: the game's own are the card's */
    if (sc_store[n]) return sc_store[n];
    u8 *b = malloc(SC_LEN); if (!b) return 0;
    int ok = 0;
    if (n > 0 || sc_owner[0]) {
        char p[320]; sc_path(n, p, sizeof p); FILE *f = fopen(p, "rb");
        if (f) { fclose(f); ok = tab_load(n, p, b); if (ok == 2) sc_dirty[n] = 1;   /* (moved: saved with the new keys at the next save) */
                 if (!ok) fprintf(stderr, "[wheel] %s is not a scores file of this version - starting %s with no scores\n", p, wheels[n].name); }
    }
    if (!ok) sc_blank(b);
    return sc_store[n] = b;
}
static void sc_out(int n) {                              /* the tables in memory belong to wheel n: keep them */
    u8 *b = sc_get(n); if (!b) return;
    for (u32 i = 0; i < SC_LEN; i++) { u8 v = MR8(SC_ADDR + i); if (b[i] != v) { b[i] = v; sc_dirty[n] = 1; } }
    if (n == 0 && !sc_owner[0]) sc_stock_real = 1;
}
static void sc_in(int n) {                               /* put wheel n's tables in memory */
    u8 *b = sc_get(n); if (!b) return;
    for (u32 i = 0; i < SC_LEN; i++) MW8(SC_ADDR + i, b[i]);
}
/* ---- videos for more than 19 songs (overrides.txt 'read movie' and 'branch vidstart').
 * The game has 19 video files; a song record names one by number (+20), and the play screen
 * opens it by that number through the file table in memory (0x18C380 reads the number).
 * A wheel can give every song its own video: songs share the 19 numbers, and the wheel's
 * "videos" list says where each song's video is. As the game reads a song's video number,
 * that number's file-table entry is pointed at this song's video (size +4, sector +8,
 * checksum +16; the entry layout read by the game's file lookup, 0x185074-0x1850CC).
 * The memory patches can't be relied on to put these entries back: a patch holds only the
 * bytes the wheel's file changed for the first song using each number, and a song sharing
 * the number can change other bytes (suspected cause of a stock song's video stopping
 * partway after a pack wheel had been used - not proven). So the game's own values for the 19 movie entries (size,
 * sector, checksum) are kept from start-up and put back on every switch. */
#define MOVIE_TOC 0x0037E604u                            /* first movie entry (MOVIE/thli_mv.m2v), 44 bytes each */
static u32 movie_stock[19][3]; static int movie_saved;
/* remember the disc's 19 movie entries (size, sector, checksum) before a wheel changes them */
static void movies_save(void) {
    if (movie_saved || !rt_ptr(MOVIE_TOC)) return;
    for (int k = 0; k < 19; k++) { u32 e = MOVIE_TOC + 44u * k; movie_stock[k][0] = MR32(e + 4); movie_stock[k][1] = MR32(e + 8); movie_stock[k][2] = MR32(e + 16); }
    movie_saved = 1;
}
/* put the disc's movie entries back (switching to DDR X's own wheel) */
static void movies_put_back(void) {
    if (!movie_saved) return;
    for (int k = 0; k < 19; k++) { u32 e = MOVIE_TOC + 44u * k; MW32(e + 4, movie_stock[k][0]); MW32(e + 8, movie_stock[k][1]); MW32(e + 16, movie_stock[k][2]); }
}
/* overrides.txt "read movie": a song record's video number, as the selected wheel wants it */
u32 rt_read_movie(u32 a, u32 v) {
    if (!active) return v;
    Wheel *w = &wheels[active];
    for (u32 i = 0; i < w->nvideos; i++)
        if (w->videos[i].rec + 20 == a) {
            MW32(w->videos[i].entry + 4, w->videos[i].size);
            MW32(w->videos[i].entry + 8, w->videos[i].sector);
            MW32(w->videos[i].entry + 16, w->videos[i].crc);
            break;
        }
    return v;
}
/* The video only starts for songs in the game's video start table (0x380580, 19 entries:
 * song id, then start times - all 0). Function 0x196F50 looks the song up there (the branch
 * at 0x196F94 goes on to the next entry when the id differs); while a wheel with more than
 * 19 videos is in use, a video song is taken as found at the first entry (times 0). */
int rt_br_vidstart(Ctx *c, int cond) {
    (void)c;
    return active && wheels[active].nvideos > 19 ? 0 : cond;
}
/* Slot 49 is the game's "SUNKiSS DROP ~Alison Side~". When it is picked, the game puts the
 * record of slot 50 or 51 (SUNKiSS DROP Japanese / English version, both hidden from the list;
 * which one: 0x18FE50) in its place - checks at 0x18E3E4 and 0x18ECB0, "number - 1 == 49".
 * So a pack song in slot 49 showed its own banner but played the stock SUNKiSS DROP music,
 * chart and title (reported: PARANOIA survivor MAX on the DDR EXTREME (AC) wheel). The branch
 * after each check (taken = not slot 49, no swap) is taken while the wheel in use has a song
 * in slot 49; the game's own wheel keeps the swap. */
int rt_br_sunk(Ctx *c, int cond) {
    (void)c;
    return active && wheels[active].has[49] ? 1 : cond;
}
/* mc.c: bytes read from / about to be written to a memory card file at file offset "pos".
 * Only the game's save file and only while a pack is selected: on reading, the stock tables
 * in it are kept and the pack's handed to the game; on writing, the pack's tables are taken
 * (and saved to its file) and the stock ones written to the card instead. */
/* (returns 0, or -1 when writing and a pack's / profile's scores file couldn't be saved: mc.c then tells the game the save failed) */
int rt_wheel_card_io(const char *path, long pos, u8 *b, size_t n, int write) {
    const char *base = path;                             /* the file's name, after the last / or \\ */
    for (const char *c = path; *c; c++) if (*c == '/' || *c == '\\') base = c + 1;
    if (strcmp(base, "BASLUS-21767system") || (!active && !sc_owner[0]) || pos < 0) return 0;
    long lo = pos > SC_FILE ? pos : SC_FILE, hi = pos + (long)n < SC_FILE + (long)SC_LEN ? pos + (long)n : SC_FILE + (long)SC_LEN;
    if (lo >= hi) return 0;
    u8 *stock = card_tab ? card_tab : (card_tab = calloc(1, SC_LEN)), *pack = sc_get(active);
    if (!stock || !pack) return write ? -1 : 0;
    for (long o = lo; o < hi; o++) {
        u8 *fb = b + (o - pos), *st = stock + (o - SC_FILE), *pk = pack + (o - SC_FILE);
        if (write) { if (*pk != *fb) { *pk = *fb; sc_dirty[active] = 1; } *fb = *st; }   /* pack's (profile's) to its file, the card's own to the card */
        else { *st = *fb; *fb = *pk; }                     /* the card's put aside, the pack's (profile's) to the game */
    }
    if (!write) sc_stock_real = 1;
    int ok = 1;
    if (write) for (int k = 0; k < nwheels; k++) if (sc_dirty[k] && !sc_save(k)) ok = 0;   /* the game is saving: so are the packs / the profile */
    fprintf(stderr, "[wheel] save %s while on %s%s%s: scores swapped (bytes %ld-%ld)\n", write ? "written" : "read", wheels[active].name, sc_owner[0] ? ", profile " : "", sc_owner, lo, hi);
    return ok ? 0 : -1;
}
/* first time a pack is ever used: copy the memory card folder to memcard0_before_wheels, just in case */
static void backup_card_once(void) {
    static int done; if (done || getenv("DDRX_MEMCARD")) return; done = 1;
#ifdef _WIN32
    system("if exist memcard0 if not exist memcard0_before_wheels xcopy /E /I /Q /Y memcard0 memcard0_before_wheels >nul");
#else
    if (system("[ ! -d memcard0 ] || [ -d memcard0_before_wheels ] || cp -r memcard0 memcard0_before_wheels") != 0) fprintf(stderr, "[wheel] memory card copy failed\n");
#endif
}
/* ---- the game's open sound files. The game streams previews and song music through two
 * stream channels (records at 0x8C7F00, 0x128 bytes each; set up at 0x19F628). Each keeps
 * the file it has open: +0x10C the open file, +0x110 / +0x114 which one (archive, file
 * number). Asked to play a file (+0 / +4), the channel's update (0x19F914) reuses the open
 * file when the numbers match, without looking at the file table again. A wheel's song
 * sits in the same slot, so the same file number as the song it replaces - and the
 * channel went on reading the old song's sectors: after F2 / F3 the song select kept
 * playing the previous wheel's preview (fixed before by pressing Right then Left for the
 * player, which asks for another file in between). Now on a switch each channel is told
 * its open file is "none of these" (file number -2), so the next request opens the file
 * again - from the file table as the new wheel has it - and the game closes the old one
 * itself (0x19F938). Measured on Linux: after a switch the preview was read from the new
 * wheel's sectors (before: the disc's). */
#define STREAM_CH 0x008C7F00u
/* make the game's stream channels forget what they have open, so the next preview is opened again from the new wheel */
static void streams_forget(void) {
    for (int ch = 0; ch < 2; ch++) MW32(STREAM_CH + 0x128u * ch + 0x114, 0xFFFFFFFEu);
}
/* Make wheel n the one in use. in_game = 0 at start-up (nothing loaded yet, only the program data changes); 1 while the game runs: the charts and art packs in its memory are swapped too. Returns 1 if the wheel changed. */
static int switch_to(int n, int in_game) {
    scan();
    if (n < 0 || n >= nwheels || n == active) return 0;
    if (n) backup_card_once();
    /* each wheel's packs are where that wheel has them (a pack that grew was moved past the
     * end of the disc); the game's own are where the disc has them */
    Blob ob[2], nb[2]; int nbl = 0;
    for (int i = 0; i < 2; i++) {
        ob[i] = active && (u32)i < wheels[active].nblobs ? wheels[active].blobs[i] : stock_blob(i);
        nb[i] = n && (u32)i < wheels[n].nblobs ? wheels[n].blobs[i] : stock_blob(i);
        if (nb[i].len) nbl = i + 1;
        if (in_game && blob_room[i] && nb[i].len > blob_room[i]) {
            fprintf(stderr, "[wheel] %s: its %s is %u bytes, more than the game made room for at start (%u) - restart the game to use this wheel\n",
                    wheels[n].name, blob_name[i], nb[i].len, blob_room[i]);
            return 0;
        }
    }
    u8 *old[4] = { 0 }, *neu[4] = { 0 };
    if (in_game) for (int i = 0; i < nbl; i++) {         /* the packs as they are now (to find them)... */
        if (!ob[i].len) continue;
        u32 sec = (ob[i].len + 2047) / 2048; old[i] = malloc((size_t)sec * 2048);
        if (old[i]) rt_cdvd_read(ob[i].lsn, sec, old[i]);
    }
    if (in_game) { sc_out(active); if (sc_dirty[active]) sc_save(active); }   /* scores: the old wheel's put aside and saved (see "scores" above) */
    else sc_get(0);                                      /* at start-up: a blank for the game's own songs, until the card is read (or the profile's file) */
    if (active) put_patches(&wheels[active], 1);
    movies_put_back();                                   /* (see rt_read_movie: the game's own video entries, whole) */
    active = n;
    if (active) put_patches(&wheels[active], 0);
    if (in_game) make_room(0);                           /* (the patches set the packs' sizes back: keep the room) */
    if (in_game) streams_forget();                       /* (see "the game's open sound files") */
    if (in_game) sc_in(active);                          /* ... and the new wheel's in (with its songs already in the song table) */
    else if (active) sc_get(active);                     /* at start-up: made now, while its songs are in the song table */
    if (in_game) for (int i = 0; i < nbl; i++) {         /* ...and as they are in the new wheel */
        u32 len = nb[i].len, sec = (len + 2047) / 2048; neu[i] = malloc((size_t)sec * 2048);
        if (!old[i] || !neu[i] || !len) continue;
        rt_cdvd_read(nb[i].lsn, sec, neu[i]);
        /* the old pack in full (its offset table says where it ends; the rest of its last
         * sector isn't part of it) */
        u32 olen = ob[i].len, used = olen;
        if (olen >= 77 * 4 + 4) { u32 last; memcpy(&last, old[i] + 76 * 4, 4); if (last < olen) used = last; }   /* (at least up to the last entry's start) */
        u32 at[4]; int k = 0;
        u32 p = pack_at_pointer(i, blob_room[i] ? blob_room[i] : olen);
        if (p) at[k++] = p;                              /* the game's own pointer to it */
        else k = find_blobs(old[i], used, at);           /* otherwise look for it */
        if (!k) { fprintf(stderr, "[wheel] %s not found in memory (not loaded yet?)\n", blob_name[i]); continue; }
        for (int j = 0; j < k; j++) { u8 *d = rt_ptr(at[j]); if (d) memcpy(d, neu[i], len); }
        blob_addr[i] = at[0];
    }
    for (int i = 0; i < 4; i++) { free(old[i]); free(neu[i]); }
    { extern u64 rt_vblank_count; rt_wheel_shown_until = rt_vblank_count + 180; }
    fprintf(stderr, "[wheel] now on wheel %d: %s\n", active, rt_wheel_name());
    return 1;
}
/* at start, before the game runs: DDRX_WHEEL=n, or the wheel that was in use last time
 * (its name, saved by the PC options menu in ddrx_settings.ini) */
static char boot_name[64];
/* the wheel to start on, by name (from the settings file) */
void rt_wheel_boot_name(const char *name) { snprintf(boot_name, sizeof boot_name, "%s", name); }
/* ---- versus with a profile on each side. The game keeps one best per chart: its record
 * keeping (0x1B10C0, called once at the end of a stage from 0x301AAC) goes through both
 * players (a loop, 0x1B1424-0x1B189C, skipping a player whose mode byte, +570 in each
 * player's block, is 0 or 7) and writes the better one into the score tables. So with two
 * profiles it is run once per player: first as the game calls it, with the other side's
 * mode byte at 0 (only the owner's run counts, into the owner's tables in memory); then,
 * from the first branch after that call (0x301AE0, overrides.txt 'branch recdone'), once
 * more with the other profile's tables put in memory and the owner side's mode byte at 0 -
 * those tables then go to the other profile's file, and the owner's are put back. The
 * results-screen record marks it sets (0x9F1C60-0x9F1C77, cleared at its start) are kept
 * from both runs. */
static int rec_state, rec_other; static u8 rec_mode[2]; static u64 rec_a0;
static void mkdirs_profile(const char *name);
#define PMODE(p) (0x8D0A00u + (u32)(p) * 0x6EEF0u + 570)
static int rec_other_side(void) {                        /* the other side (another profile, or none), both sides playing; else -1 */
    extern char rt_profile[2][24]; extern int rt_opt_ghost;
    if (!sc_owner[0] || rt_opt_ghost) return -1;
    for (int o = 0; o < 2; o++)
        if (strcmp(rt_profile[o], sc_owner) && !strcmp(rt_profile[o ^ 1], sc_owner)) {
            u8 a = MR8(PMODE(0)), b = MR8(PMODE(1));
            return a && a != 7 && b && b != 7 ? o : -1;
        }
    return -1;
}
void rt_enter_rec(Ctx *c) {                              /* 0x1B10C0: the game keeps its records */
    { extern void rt_stats_show(void); if (!rec_state) rt_stats_show(); }   /* the song is over: timing breakdown (rt.c) */
    if (rec_state) return;
    int o = rec_other_side(); if (o < 0) return;
    rec_state = 1; rec_other = o; rec_a0 = c->r[4];
    rec_mode[0] = MR8(PMODE(0)); rec_mode[1] = MR8(PMODE(1));
    MW8(PMODE(o), 0);                                    /* first: the owner's side only */
}
int rt_br_recdone(Ctx *c, int cond) {                    /* 0x301AE0: just after it */
    if (rec_state != 1) return cond;
    extern char rt_profile[2][24];
    int o = rec_other; rec_state = 2;
    MW8(PMODE(0), rec_mode[0]); MW8(PMODE(1), rec_mode[1]);
    static u8 mine[SC_LEN], theirs[SC_LEN]; u32 marks[6];
    for (u32 i = 0; i < SC_LEN; i++) mine[i] = MR8(SC_ADDR + i);
    for (int k = 0; k < 6; k++) marks[k] = MR32(0x009F1C60u + 4u * k);
    char p[320]; tab_path(rt_profile[o], active, p, sizeof p);
    int to_card = !rt_profile[o][0] && !active;          /* no profile on the game's own songs: the card's tables */
    if (to_card) { if (card_tab) memcpy(theirs, card_tab, SC_LEN); else sc_blank(theirs); }
    else if (!tab_load(active, p, theirs)) sc_blank(theirs);   /* (a profile's first time on this wheel: no scores yet) */
    for (u32 i = 0; i < SC_LEN; i++) MW8(SC_ADDR + i, theirs[i]);
    MW8(PMODE(o ^ 1), 0);                                /* then: the other side only, into its own tables */
    Ctx keep = *c;
    c->r[4] = rec_a0; c->r[31] = 0; rt_call(c, 0x001B10C0u);
    *c = keep;
    for (u32 i = 0; i < SC_LEN; i++) { theirs[i] = MR8(SC_ADDR + i); MW8(SC_ADDR + i, mine[i]); }
    for (int k = 0; k < 6; k++) MW32(0x009F1C60u + 4u * k, marks[k] | MR32(0x009F1C60u + 4u * k));
    MW8(PMODE(0), rec_mode[0]); MW8(PMODE(1), rec_mode[1]);
    if (to_card) {                                       /* goes to the card with the game's next save (rt_wheel_card_io) */
        if (!card_tab) card_tab = malloc(SC_LEN);
        if (card_tab) memcpy(card_tab, theirs, SC_LEN);
        fprintf(stderr, "[profile] versus: player %d's records kept for no profile (the memory card)\n", o + 1);
    }
    else {
        if (rt_profile[o][0]) mkdirs_profile(rt_profile[o]);
        if (tab_write(p, theirs, active)) fprintf(stderr, "[profile] versus: player %d's records kept in %s\n", o + 1, p);
        else fprintf(stderr, "[profile] SAVE FAILED: versus: player %d's records couldn't be saved to %s - the old file was kept\n", o + 1, p);
    }
    rec_state = 0;
    return cond;
}
/* ---- profiles: which profile's tables are in use (see "scores" above) */
static char owner_want[32]; static int owner_pending;
static void owner_now(char *out, size_t n) {             /* the owner the menu's choices give */
    extern char rt_profile[2][24]; extern int rt_opt_ghost;
    int h = rt_opt_ghost == 2 ? 1 : 0;                   /* the side you play */
    const char *o = rt_profile[h][0] ? rt_profile[h] : (!rt_opt_ghost && rt_profile[h ^ 1][0]) ? rt_profile[h ^ 1] : "";
    snprintf(out, n, "%s", o);
}
/* make profiles/NAME and its ghosts folder if missing */
static void mkdirs_profile(const char *name) {
#ifdef _WIN32
    CreateDirectoryA("profiles", 0); char d[80]; snprintf(d, sizeof d, "profiles\\%s", name); CreateDirectoryA(d, 0);
#else
    mkdir("profiles", 0777); char d[80]; snprintf(d, sizeof d, "profiles/%s", name); mkdir(d, 0777);
#endif
}
/* Put the new owner's tables in. Every unsaved table of the current owner is saved first; if
 * any save fails, nothing changes - the current profile and its tables stay loaded (a new
 * record may exist only in memory) and the change is tried again at the next song list.
 * Before, the tables were let go even when saving failed (found by a code review). */
static void wheel_note(const char *msg);
static void owner_apply(int in_game) {
    if (!owner_pending) return;
    owner_pending = 0;
    if (!strcmp(owner_want, sc_owner)) return;
    if (in_game) sc_out(active);
    int failed = 0;
    for (int k = 0; k < nwheels; k++) if (sc_dirty[k] && !sc_save(k)) failed++;
    if (failed) {
        owner_pending = 1;                               /* (tried again next time) */
        if (in_game) sc_in(active);                      /* (the same owner's tables, as they were) */
        fprintf(stderr, "[profile] NOT CHANGED: %d scores file%s of %s couldn't be saved - keeping that profile so nothing is lost; trying again at the next song list\n",
                failed, failed == 1 ? "" : "s", sc_owner[0] ? sc_owner : "no profile");
        wheel_note("PROFILE NOT CHANGED: SCORES COULD NOT BE SAVED");
        return;
    }
    for (int k = 0; k < nwheels; k++) { if (sc_store[k]) { free(sc_store[k]); sc_store[k] = 0; } sc_dirty[k] = 0; }
    snprintf(sc_owner, sizeof sc_owner, "%s", owner_want);
    if (sc_owner[0]) { mkdirs_profile(sc_owner); backup_card_once(); }
    if (in_game) sc_in(active);
    fprintf(stderr, "[profile] scores now %s%s\n", sc_owner[0] ? "of profile " : "with no profile (the memory card's)", sc_owner);
}
/* the menu changed a profile (or the ghost's side): note the owner wanted */
void rt_profiles_changed(void) {
    owner_now(owner_want, sizeof owner_want);
    owner_pending = strcmp(owner_want, sc_owner) != 0;
    if (owner_pending) fprintf(stderr, "[profile] scores will be %s%s from the next song list\n", owner_want[0] ? "of profile " : "with no profile", owner_want);
}
/* ---- Find a song (Tab menu, plat_win32.c). Titles: a pack's come from its wheel file (the
 * converter writes them in); the game's own are read from the game program in memory at
 * start-up, before any wheel changes it - nothing of the game's is stored in our files.
 *  - The song table: 77 records of 0x98 bytes, each starting with the song's 4-5 letter code
 *    and then its number (1..77) twice (the same check as songtools/ddrx_converter.py).
 *  - The titles: the program has a list of "code", "title" strings one after the other.
 *    A code counts there when the string after it is printable and so is the one after that
 *    (the next code, or a second title). Checked on SLUS-21767: 76 of the 77 titles found;
 *    "sunk" has no title next to its code, so it is shown (and found) by its code. */
/* (the game's own titles into wheels[0].title, from the program in memory) */
static void stock_titles(void) {
    const u8 *m = rt_ram; const u32 lo = 0x100000, hi = 0x1000000;   /* where the program is loaded (it is about 3 MB) */
    u32 tab = 0;
    for (u32 a = lo; a + 77 * 0x98 < hi && !tab; a += 4) {
        int ok = 1;
        for (int i = 0; i < 77 && ok; i++) {
            const u8 *r = m + a + i * 0x98; int n = 0;
            while (n < 6 && ((r[n] >= 'a' && r[n] <= 'z') || (r[n] >= '0' && r[n] <= '9'))) n++;
            u16 n1, n2; memcpy(&n1, r + 6, 2); memcpy(&n2, r + 8, 2);
            ok = n >= 4 && n <= 5 && r[n] == 0 && n1 == i + 1 && n2 == i + 1;
        }
        if (ok) tab = a;
    }
    if (!tab) { fprintf(stderr, "[find] the game's song table wasn't found - Find a song only knows the packs' songs\n"); return; }
    char code[77][6]; int found = 0;
    for (int i = 0; i < 77; i++) { memcpy(code[i], m + tab + i * 0x98, 6); code[i][5] = 0; snprintf(wheels[0].title[i], sizeof wheels[0].title[i], "%s", code[i]); }
    /* one pass over the program: every printable string that follows a code of ours */
    for (u32 p = lo + 1; p + 160 < hi; p++) {
        if (m[p - 1] != 0 || m[p] < '0' || m[p] > 'z') continue;
        int n = 0; while (n < 6 && ((m[p + n] >= 'a' && m[p + n] <= 'z') || (m[p + n] >= '0' && m[p + n] <= '9'))) n++;
        if ((n != 4 && n != 5) || m[p + n] != 0) continue;
        int i = 0; while (i < 77 && (strlen(code[i]) != (size_t)n || memcmp(code[i], m + p, n))) i++;
        if (i == 77 || strcmp(wheels[0].title[i], code[i])) continue;   /* not ours, or already has its title */
        const u8 *t = m + p + n + 1; int tl = 0, ok = 1;
        while (tl < 80 && t[tl]) { if (t[tl] < 32 || t[tl] == 127) ok = 0; tl++; }
        if (!ok || tl == 0 || tl >= 80 || !memcmp(t, "MUSIC/", 6) || !memcmp(t, "SEL/", 4) || !memcmp(t, "MOVIE/", 6)) continue;
        const u8 *nx = t + tl + 1; int nl = 0;
        while (nl < 90 && nx[nl]) { if (nx[nl] < 32 || nx[nl] == 127) ok = 0; nl++; }
        if (!ok || nl >= 90) continue;
        snprintf(wheels[0].title[i], sizeof wheels[0].title[i], "%.*s", tl < 61 ? tl : 61, (const char *)t); found++;
    }
    fprintf(stderr, "[find] the game's own songs: %d of 77 titles found\n", found);
}
/* A title or search text (UTF-8) cut down to what matters for matching: letters and digits,
 * capitals made small ("Put 'Em Up" -> "putemup"). Full-width Latin letters and digits count
 * as the plain ones; other characters past ASCII (kana, kanji, accented letters ...) are kept
 * as they are, except spaces and punctuation (U+2000-206F, U+3000-303F, the full-width ASCII
 * punctuation and the katakana middle dot), so a Japanese title still has a search key. */
static void squash(const char *s, char *out, int n) {
    const unsigned char *p = (const unsigned char *)s; int k = 0;
    while (*p && k < n - 5) {
        unsigned c = *p, len = 1;                        /* one UTF-8 character: its code point and length */
        if (c >= 0xF0 && p[1] && p[2] && p[3]) { c = ((c & 7) << 18) | ((p[1] & 63u) << 12) | ((p[2] & 63u) << 6) | (p[3] & 63u); len = 4; }
        else if (c >= 0xE0 && p[1] && p[2]) { c = ((c & 15) << 12) | ((p[1] & 63u) << 6) | (p[2] & 63u); len = 3; }
        else if (c >= 0xC0 && p[1]) { c = ((c & 31) << 6) | (p[1] & 63u); len = 2; }
        if (c >= 0xFF01 && c <= 0xFF5E) c -= 0xFEE0;    /* full-width ASCII -> ASCII */
        if (c < 0x80) {
            if (c >= 'A' && c <= 'Z') out[k++] = (char)(c + 32); else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out[k++] = (char)c;
        } else if (!(c >= 0x2000 && c <= 0x206F) && !(c >= 0x3000 && c <= 0x303F) && c != 0x30FB && c != 0xA0 && !(c >= 0xFF01 && c <= 0xFF65)) {
            memcpy(out + k, p, len); k += (int)len;      /* (kept as its UTF-8 bytes) */
        }
        p += len;
    }
    out[k] = 0;
}
/* Find a song: songs on every wheel whose title has q in it (titles that start with it first,
 * then wheel order). Fills up to max (wheel, slot, title) and returns how many match in all. */
int rt_song_search(const char *q, int *wh, int *slot, const char **title, int max) {
    char qs[128]; squash(q, qs, sizeof qs);
    if (!qs[0]) return 0;
    scan();                                              /* (packs added since: their songs too) */
    int n = 0;
    for (int pass = 0; pass < 2; pass++)                 /* 0: title starts with it; 1: has it further in */
        for (int w = 0; w < nwheels; w++) for (int s = 0; s < 77; s++) {
            if (!wheels[w].title[s][0] || (w && !wheels[w].has[s])) continue;
            char ts[128], as[128]; squash(wheels[w].title[s], ts, sizeof ts); squash(wheels[w].alt[s], as, sizeof as);
            const char *t1 = strstr(ts, qs), *t2 = as[0] ? strstr(as, qs) : 0;   /* the title or the second name */
            int starts = t1 == ts || t2 == as, has = t1 || t2;
            if (pass == 0 ? !starts : (!has || starts)) continue;
            if (n < max) { wh[n] = w; slot[n] = s; title[n] = wheels[w].title[s]; }
            n++;
        }
    return n;
}
/* a wheel's name, for the result list */
const char *rt_wheel_name_of(int w) { return w >= 0 && w < nwheels ? wheels[w].name : ""; }
/* ---- the jump. The song select keeps its list in a structure the game makes on its heap; a
 * pointer to it is at SS_PTR. MEASURED on the Linux test build (SLUS-21767, song select with
 * Right / Left presses and memory snapshots): at +0x160 the cursor (u16, place in the list), at
 * +0x162 how many songs the list has (u16), at +0x166 the list itself (u16 song slot numbers in
 * wheel order: the songs that are unlocked, of the wheel in use).
 * Writing the cursor is NOT enough (found after the first Windows try): the preview and the
 * song details follow it, but the wheel picture is a ring of song slots the screen fills when
 * it starts and moves only when it scrolls, so it kept showing the first song. So the cursor
 * is never written: the runtime taps Right or Left for the player (rt_pad_inject, the shorter
 * way round) and reads the cursor after each tap until it is on the song - the game does the
 * scrolling itself, picture and all. Taps the screen ignores (its opening animation) just
 * repeat; it gives up after 30 s or if the screen goes away. */
#define SS_PTR 0x4EC9B0u
static int jump_wheel = -1, jump_slot = -1, jump_restart, jump_fresh;   /* the song asked for; restart the song select for it; the scene was just set up */
static int drive_to = -1, drive_n; static u64 drive_from;   /* tapping towards this place in the list (-1 = not); taps so far; when it started */
static char note[80]; static u64 note_until;            /* a message under the wheel name (gs.c), e.g. a locked song */
/* show a message under the wheel name for 5 s (a locked song; a profile change that had to wait) */
static void wheel_note(const char *msg) { extern u64 rt_vblank_count; snprintf(note, sizeof note, "%s", msg); note_until = rt_vblank_count + 300; }
/* the on-screen note for Find a song, or 0 when there is none to show now */
const char *rt_wheel_note(void) { extern u64 rt_vblank_count; return note[0] && rt_vblank_count < note_until ? note : 0; }
/* Find a song picked one: switch to its wheel if needed (as F2 does) and put the cursor on it
 * when the song select screen next starts (restarted now if it is on screen). */
void rt_song_goto(int w, int slot) {
    if (w < 0 || w >= nwheels || slot < 0 || slot >= 77) return;
    { extern u16 rt_pad_inject[2]; if (drive_to >= 0) rt_pad_inject[0] = 0; } drive_to = -1;   /* (an earlier one still tapping: stopped) */
    jump_wheel = w; jump_slot = slot; jump_restart = 1; note[0] = 0;
    if (w != (pending >= 0 ? pending : active)) rt_wheel_request = w;
    fprintf(stderr, "[find] going to \"%s\" (wheel %d: %s)\n", wheels[w].title[slot], w, w ? wheels[w].name : "DDR X");
}
/* the song select's first frame: put the cursor on the song asked for (see above) */
static void jump_apply(void) {
    extern u64 rt_vblank_count;
    int w = jump_wheel, s = jump_slot; jump_wheel = jump_slot = -1; jump_restart = 0;
    if (s < 0) return;
    if (w != active) { fprintf(stderr, "[find] the wheel was changed since - not moving the cursor\n"); return; }
    u32 ob = MR32(SS_PTR); u16 n = 0;
    if (ob >= 0x100000 && ob < 0x2000000 - 0x400) n = MR16(ob + 0x162);
    if (!n || n > 256) { fprintf(stderr, "[find] the song list wasn't where it was measured (%08X) - not moving the cursor\n", ob); return; }
    for (u32 p = 0; p < n; p++) if (MR16(ob + 0x166 + 2 * p) == s) {
        drive_to = (int)p; drive_n = 0; drive_from = rt_vblank_count;   /* rt_wheel_poll taps towards it */
        fprintf(stderr, "[find] moving the cursor to \"%s\" (place %u of %u, now at %u)\n", wheels[w].title[s], p + 1, n, MR16(ob + 0x160) + 1);
        return;
    }
    wheel_note("LOCKED: TURN ON UNLOCK IN THE TAB MENU");
    fprintf(stderr, "[find] \"%s\" isn't on the song list (locked?)\n", wheels[w].title[s]);
}
/* at start-up: apply the saved profile, list the wheel files, select the saved wheel */
void rt_wheel_boot(void) {
    rt_profiles_changed(); owner_apply(0);               /* the profile chosen last time (before the card is read) */
    stock_titles();                                      /* (Find a song: while memory still holds the game's own song table) */
    scan();
    const char *e = getenv("DDRX_WHEEL"); int n = e ? atoi(e) : 0;
    if (!e && boot_name[0]) for (int i = 1; i < nwheels; i++) if (!strcmp(wheels[i].name, boot_name)) n = i;
    rt_wheel_request = -1;
    movies_save();                                       /* before any wheel changes them */
    if (n > 0 && n < nwheels) switch_to(n, 0);
    make_room(1);                                        /* before the game loads its packs */
}
/* ---- switching while the game runs. A switch is first only noted (pending); it is carried
 * out when the song select scene is set up, so the scene builds its list, titles and banners
 * from the new wheel. On the song select screen itself the scene is restarted for that. */
static int pending = -1, restarting;
/* the wheel waiting to be switched to (-1 none) and its name, for the on-screen message */
int rt_wheel_pending(void) { return pending; }
/* name of the wheel that's been asked for but hasn't kicked in yet ("" if none) */
const char *rt_wheel_pending_name(void) { return pending < 0 ? "" : pending ? wheels[pending].name : "DDR X"; }
/* Find a song: one frame of moving towards drive_to (see the jump above). More than 2 songs
 * away the button is held (the wheel scrolls faster when held); then taps, held for 2 frames
 * and let go for 2, so the game sees each as a new press. If it goes past, it comes back. */
static void drive_step(void) {
    extern u64 rt_vblank_count; extern u16 rt_pad_inject[2];
    u32 ob = MR32(SS_PTR); u16 n = 0, c = 0;
    if (ob >= 0x100000 && ob < 0x2000000 - 0x400) { n = MR16(ob + 0x162); c = MR16(ob + 0x160); }
    int done = 0;
    if (!n || n > 256 || drive_to >= n) { fprintf(stderr, "[find] the song list went away - stopped moving the cursor\n"); done = 1; }
    else if (c == drive_to) { fprintf(stderr, "[find] cursor on the song after %d taps (%.1f s)\n", drive_n, (rt_vblank_count - drive_from) / 60.0); done = 1; }
    else if (rt_vblank_count - drive_from > 30 * 60) { fprintf(stderr, "[find] gave up moving the cursor after 30 s (place %u, wanted %d)\n", c + 1, drive_to + 1); done = 1; }
    if (done) { rt_pad_inject[0] = 0; drive_to = -1; return; }
    int fwd = (drive_to - c + n) % n;                    /* Right moves down the list (wraps round); Left the other way */
    u16 btn = fwd <= n - fwd ? 0x0020 : 0x0080;          /* (pad bits: 0x20 Right, 0x80 Left) */
    int away = (fwd <= n - fwd ? fwd : n - fwd) > 2;     /* away (more than 2 songs off): hold it (the wheel speeds up when held); the last 2: separate taps, so it stops on the song */
    int ph = (int)((rt_vblank_count - drive_from) & 3);
    rt_pad_inject[0] = away || ph < 2 ? btn : 0;   /* ("far" is a Windows macro - it broke the Windows build) */
    if (ph == 0) drive_n++;
}
void rt_wheel_poll(void) {                               /* once per VBlank (kernel.c) */
    extern u64 rt_vblank_count;
    if (drive_to >= 0) drive_step();                     /* Find a song: tapping towards the song */
    { static int tf = -1, tn; if (tf < 0) { const char *e = getenv("DDRX_WHEELAT"); tf = 0; if (e) sscanf(e, "%d:%d", &tf, &tn); }   /* testing: "frame:wheel" */
      if (tf && (int)rt_vblank_count == tf) rt_wheel_request = tn; }
    if (rt_wheel_request == -1) return;
    scan();
    int from = pending >= 0 ? pending : active;
    int n = rt_wheel_request == -2 ? (from + 1) % nwheels : rt_wheel_request == -3 ? (from + nwheels - 1) % nwheels : rt_wheel_request;
    rt_wheel_request = -1;
    if (n < 0 || n >= nwheels) return;
    pending = n == active ? -1 : n;
    rt_wheel_shown_until = rt_vblank_count + 240;
    fprintf(stderr, "[wheel] asked for wheel %d: %s\n", n, n ? wheels[n].name : "DDR X");
}
void rt_enter_wheel_setup(Ctx *c) {                      /* 0x2C22E0: song select set-up */
    (void)c;
    restarting = 0; jump_fresh = 1;                      /* (Find a song: the cursor is set at the scene's first frame) */
    owner_apply(1);                                      /* a new profile's scores (see "profiles") */
    if (pending >= 0) { int n = pending; pending = -1; switch_to(n, 1); }
}
void rt_enter_wheel_update(Ctx *c) {                     /* 0x2C0650: song select, every frame */
    if (jump_fresh) { jump_fresh = 0; if (jump_slot >= 0 && pending < 0) jump_apply(); }   /* Find a song */
    if ((pending < 0 && !owner_pending && !jump_restart) || restarting) return;
    u64 a0 = c->r[4], ra = c->r[31], v0 = c->r[2];
    c->r[31] = 0; rt_call(c, 0x001A0210u);               /* scene state: 3 = running (measured on the song select screen) */
    if ((s32)c->r[2] == 3) {
        restarting = 1; jump_restart = 0;
        c->r[4] = 11; c->r[31] = 0; rt_call(c, 0x001A0450u);   /* next scene = song select again */
        c->r[4] = 5;  c->r[31] = 0; rt_call(c, 0x001A0250u);   /* state 5 = end this scene */
        fprintf(stderr, "[wheel] restarting song select\n");
    }
    c->r[4] = a0; c->r[31] = ra; c->r[2] = v0;
}
