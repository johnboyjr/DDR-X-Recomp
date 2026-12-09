/* DDR X recomp runtime - memory card (mcserv) answered in C.
 *
 * The card is a folder on the PC ("memcard0" in the current folder, or DDRX_MEMCARD):
 * each card directory is a sub-folder, each file a file. Only slot 1 has a card.
 *
 * Command numbers and argument layouts are the ones the game's libmc uses, worked out
 * from its code (functions 0x124538-0x125F68). The 48-byte send block is w[0..11]:
 *   1  GetInfo  w0 port; w7 = EE result area: +0 type (2 = PS2), +4 free clusters, +0x90 format
 *   2  Open     w1 port?, w2 mode, path at byte 20                          -> fd
 *   3  Close    w0 fd
 *   4  Seek     w0 fd, w4 offset, w5 origin                                  -> position
 *   5  Read     w0 fd, w3 size, w6 EE buffer, w7 = EE "unaligned" area (we set it to 0/0)
 *   6  Write    w0 fd, w3 aligned size, w5 head bytes (copied at byte 32), w6 aligned EE address
 *   13 GetDir   w3 max entries, w4 EE table (64 bytes per entry), pattern at byte 20
 * Others are logged by iop.c until the game needs them.
 *
 * Saving safely (results the game is given are libmc's own codes, as this file already
 * used them: -4 no such file, -7 no free handle; -3 = "card full", used here for any
 * failed save - WHICH code the game expects for a failed write was NOT checked):
 *  - A file opened for writing is worked on as a copy, "<name>.saving", next to it (made
 *    from the old file, or empty when the game asks for a new one). The real file is only
 *    replaced at Close, in one step (plat_replace_file), and only when every write and the
 *    close went through - so a failed or cut-short save leaves the old save as it was.
 *  - A failed write or flush is reported to the game (-3) instead of "all bytes written",
 *    and so is a failed close / replace. Also when the scores the song wheels and profiles
 *    keep in files of their own (wheels.c rt_wheel_card_io) could not be saved: those are
 *    the scores the player sees, so the game should not say they were saved.
 *  - A failed seek (or a position that can't be read back) is also a failed save: the game
 *    gets -3, and for a file being written nothing more is written and the ".saving" copy is
 *    not put in place at Close (its next writes would have landed in the wrong place).
 *    Once a file being written has failed, later writes to it are refused (-3) too.
 *  - DDRX_MCFAIL=1 (test): every write fails as if the drive were full. */
#include "rt.h"
#include "plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#define mkdir_(p) _mkdir(p)
#else
#include <dirent.h>
#include <sys/stat.h>
#define mkdir_(p) mkdir(p, 0755)
#endif

extern int rt_verbose;
/* the PC folder that stands for the card: memcard0 in the current folder, or DDRX_MEMCARD (tests) */
static const char *root(void) { const char *r = getenv("DDRX_MEMCARD"); return r ? r : "memcard0"; }
/* a card path ("/BASLUS-21767system/icon.sys") -> the PC path under that folder */
static void host_path(const char *p, char *out, int n) {
    while (*p == '/') p++;
    snprintf(out, n, "%s/%s", root(), p);
}

/* ---- open files: the FILE (for a file being written: the ".saving" copy), the card file's
 * own PC path, and for one being written whether anything failed (it is then not put in place) */
static FILE *fds[32]; static char fd_path[32][300]; static int fd_writing[32], fd_failed[32];
/* the ".saving" copy's name */
static void saving_path(const char *path, char *out, size_t n) { snprintf(out, n, "%s.saving", path); }
/* copy file a to b (the old save into its ".saving" copy); 1 if done (a missing = an empty copy) */
static int copy_file(const char *a, FILE *to) {
    FILE *from = fopen(a, "rb"); if (!from) return 1;
    char buf[65536]; size_t k; int ok = 1;
    while ((k = fread(buf, 1, sizeof buf, from)) > 0) if (fwrite(buf, 1, k, to) != k) { ok = 0; break; }
    if (ferror(from)) ok = 0;
    fclose(from);
    return ok && fflush(to) == 0 && fseek(to, 0, SEEK_SET) == 0;
}
/* close file fd; a file being written is put in place of the old one if all went well. 0, or -3 if the save failed (the old file is then kept) */
static int close_fd(int fd) {
    FILE *f = fds[fd]; fds[fd] = 0;
    if (!f) return 0;
    if (!fd_writing[fd]) { fclose(f); return 0; }
    char tmp[320]; saving_path(fd_path[fd], tmp, sizeof tmp);
    int ok = !fd_failed[fd];
    if (fflush(f) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    if (ok && !plat_replace_file(tmp, fd_path[fd])) ok = 0;
    if (!ok) { remove(tmp); fprintf(stderr, "[mc] SAVE FAILED: %s could not be written - the old file was kept (is the drive full?)\n", fd_path[fd]); return -3; }
    return 0;
}

/* ---- wildcard match for GetDir patterns: * = any run of characters, ? = any one
 * (the game asks for everything in its save folder, "BASLUS-21767system" + "/" + "*") */
static int wild(const char *pat, const char *s) {
    if (!*pat) return !*s;
    if (*pat == '*') return wild(pat + 1, s) || (*s && wild(pat, s + 1));
    if (*pat == '?') return *s && wild(pat + 1, s + 1);
    return *pat == *s && wild(pat + 1, s + 1);
}
static void put_time(u32 a) {                     /* sceMcStDateTime: unk, sec, min, hour, day, month, year */
    time_t t = time(0); struct tm *m = localtime(&t);
    MW8(a, 0); MW8(a + 1, m->tm_sec); MW8(a + 2, m->tm_min); MW8(a + 3, m->tm_hour);
    MW8(a + 4, m->tm_mday); MW8(a + 5, m->tm_mon + 1); MW16(a + 6, m->tm_year + 1900);
}
/* GetDir: list a card folder into the game's table, 64 bytes per entry: +0 / +8 created and changed time, +16 size, +20 attributes (0x8427 folder, 0x8497 file), +32 name. Returns the number of entries, -4 if the folder isn't there. */
static int getdir(const char *pattern, u32 table, int maxent) {
    char dir[300], pat[64];
    const char *slash = strrchr(pattern, '/');
    if (slash) { char d[256]; int l = slash - pattern; memcpy(d, pattern, l); d[l] = 0; host_path(d, dir, sizeof dir); snprintf(pat, sizeof pat, "%s", slash + 1); }
    else { host_path("", dir, sizeof dir); snprintf(pat, sizeof pat, "%s", pattern); }
    int n = 0;
#ifdef _WIN32
    char q[320]; snprintf(q, sizeof q, "%s/*", dir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(q, &fd);
    if (h == INVALID_HANDLE_VALUE) return -4;
    do { const char *name = fd.cFileName; int isdir = fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY; u32 size = fd.nFileSizeLow;
#else
    DIR *d = opendir(dir); if (!d) return -4;
    struct dirent *de;
    while ((de = readdir(d))) { const char *name = de->d_name; char fp[600]; snprintf(fp, sizeof fp, "%s/%s", dir, name);
        struct stat st; if (stat(fp, &st)) continue; int isdir = S_ISDIR(st.st_mode); u32 size = (u32)st.st_size;
#endif
        if (!strcmp(name, ".") || !strcmp(name, "..") || !wild(pat, name)) continue;
        if (n < maxent && table) {
            u32 e = table + n * 64;
            for (int i = 0; i < 64; i++) MW8(e + i, 0);
            put_time(e); put_time(e + 8);
            MW32(e + 16, isdir ? 0 : size);
            MW16(e + 20, isdir ? 0x8427 : 0x8497);
            for (int i = 0; i < 31 && name[i]; i++) MW8(e + 32 + i, name[i]);
        }
        n++;
#ifdef _WIN32
    } while (FindNextFileA(h, &fd)); FindClose(h);
#else
    } closedir(d);
#endif
    return n < maxent ? n : maxent;
}

/* copy the text at a byte offset of the call's data (paths sit at byte 20), never reading past the data */
static void str_at(const u8 *in, int insz, int off, char *out, int n) {
    int i = 0; for (; i < n - 1 && off + i < insz && in[off + i]; i++) out[i] = in[off + i]; out[i] = 0;
}

/* one memory card call (numbers and layouts: see the top of this file). Returns the call's result, or -9999 for a call not handled here. */
int rt_mc_call(int fno, u32 *w, u8 *in, int insz, u8 *out, int outsz) {
    char p[256], hp[300];
    switch (fno) {
    case 1: {                                            /* GetInfo */
        if (w[0] != 0) return -10;                       /* slot 2: no card */
        mkdir_(root());
        u32 a = w[7];
        if (a) { MW32(a, 2); MW32(a + 4, 0x1F00); MW32(a + 0x90, 1); }
        static int first = 1; int r = first ? -1 : 0; first = 0;    /* -1 = "a new card was put in" */
        return r;
    }
    case 13: {                                           /* GetDir */
        str_at(in, insz, 20, p, sizeof p);
        int r = getdir(p, w[4], (int)w[3]);
        if (rt_verbose) fprintf(stderr, "[mc] getdir %s -> %d\n", p, r);
        return r;
    }
    case 2: {                                            /* Open */
        str_at(in, insz, 20, p, sizeof p); host_path(p, hp, sizeof hp);
        u32 mode = w[2];
        if (rt_verbose) fprintf(stderr, "[mc] open %s mode %X\n", p, mode);
        if (mode & 0x40) { mkdir_(hp); return 0; }        /* mkdir: Sony libmc opens with 0x40 */
        int fd = -1; for (int i = 1; i < 32; i++) if (!fds[i]) { fd = i; break; }
        if (fd < 0) return -7;
        FILE *f; int writing = (mode & 0x200) || (mode & 2);
        if (!writing) f = fopen(hp, "rb");
        else {                                           /* for writing: a ".saving" copy, put in place at Close */
            FILE *old = (mode & 0x200) ? 0 : fopen(hp, "rb");
            if (!(mode & 0x200) && !old) return -4;      /* (opening a file that isn't there for change, not create: as before) */
            if (old) fclose(old);
            char tmp[320]; saving_path(hp, tmp, sizeof tmp);
            f = fopen(tmp, "w+b");
            if (f && !(mode & 0x200) && !copy_file(hp, f)) { fclose(f); remove(tmp); f = 0; }
            if (!f) { fprintf(stderr, "[mc] SAVE FAILED: can't make %s - is the drive full or the folder read-only?\n", tmp); return -3; }
        }
        if (!f) return -4;
        fds[fd] = f; snprintf(fd_path[fd], sizeof fd_path[fd], "%s", hp); fd_writing[fd] = writing; fd_failed[fd] = 0;
        return fd;
    }
    case 18: return 30;                                  /* GetEntSpace: free directory entries (plenty) */
    case 3: return w[0] < 32 ? close_fd((int)w[0]) : 0;   /* Close (a file being written is put in place now) */
    case 4: {                                            /* Seek */
        FILE *f = w[0] < 32 ? fds[w[0]] : 0; if (!f) return -4;
        long pos = -1;
        if (fseek(f, (s32)w[4], (int)w[5]) == 0) pos = ftell(f);
        if (pos < 0) {                                   /* failed: a file being written is not put in place (see the top) */
            if (fd_writing[w[0]]) fd_failed[w[0]] = 1;
            fprintf(stderr, "[mc] %s: couldn't move to offset %d (from %u) in %s - the game is told it failed\n", fd_writing[w[0]] ? "SAVE FAILED" : "read error", (int)(s32)w[4], w[5], fd_path[w[0]]);
            return -3;
        }
        return (int)pos;
    }
    case 5: {                                            /* Read */
        FILE *f = w[0] < 32 ? fds[w[0]] : 0; if (!f) return -4;
        u32 n = w[3], buf = w[6]; static u8 tmp[1 << 20];
        if (n > sizeof tmp) n = sizeof tmp;
        long pos = ftell(f);
        size_t got = fread(tmp, 1, n, f);
        { extern int rt_wheel_card_io(const char *, long, u8 *, size_t, int);   /* song wheels: each pack has its own scores (wheels.c) */
          rt_wheel_card_io(fd_path[w[0]], pos, tmp, got, 0); }
        for (size_t i = 0; i < got; i++) MW8(buf + i, tmp[i]);
        if (w[7]) { MW32(w[7], 0); MW32(w[7] + 4, 0); }   /* nothing left for the unaligned-copy step */
        return (int)got;
    }
    case 6: {                                            /* Write */
        FILE *f = w[0] < 32 ? fds[w[0]] : 0; if (!f) return -4;
        if (fd_failed[w[0]]) return -3;                  /* this save already failed (a write or seek): nothing more goes into it */
        u32 head = w[5], n = w[3], a = w[6];
        if (head > 16) head = 16;
        /* the bytes go through one buffer first, so the song-wheel code can see (and for the
         * save's score tables, swap) them before they reach the card (wheels.c) */
        static u8 wb[(1 << 20) + 16]; if (n > (1u << 20)) n = 1u << 20;
        for (u32 i = 0; i < head; i++) wb[i] = in[32 + i];
        for (u32 i = 0; i < n; i++) wb[head + i] = MR8(a + i);
        long pos = ftell(f);
        int scores_ok = 1;
        { extern int rt_wheel_card_io(const char *, long, u8 *, size_t, int);
          scores_ok = rt_wheel_card_io(fd_path[w[0]], pos, wb, head + n, 1) >= 0; }
        static int fail = -1; if (fail < 0) fail = getenv("DDRX_MCFAIL") && *getenv("DDRX_MCFAIL") == '1';
        int ok = !fail && fwrite(wb, 1, head + n, f) == head + n && fflush(f) == 0;
        if (!ok || !scores_ok) {
            fd_failed[w[0]] = 1;
            fprintf(stderr, "[mc] SAVE FAILED: %s while writing %s - the game is told the save failed\n", ok ? "the scores file couldn't be saved" : "the drive refused the data", fd_path[w[0]]);
            return -3;
        }
        return (int)(head + n);
    }
    }
    return -9999;   /* not handled: iop.c logs it */
}
