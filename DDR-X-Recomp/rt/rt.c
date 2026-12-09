/* DDR X recomp runtime - core: memory, ELF loading, indirect calls, CPU helpers.
 * Also here, because they are small and hook straight into game code (overrides.txt):
 * unlock all songs / everything, autoplay, EARLY/LATE, centred arrows, one-panel shock arrows.
 * Rough map of the file, top to bottom:
 *   load_elf            the game's program into memory
 *   find_fn / rt_call   calls through a register (function pointers) -> recompiled C function
 *   rt_read_unlock      "Unlock" (all songs / everything) and song-wheel slot hiding
 *   shock_fixup         one-panel shock arrows for converted songs
 *   rt_br_ap_*          autoplay
 *   rt_br_el_judge      EARLY / LATE (and autoplay's chosen judgment)
 *   rt_read_center      centre the arrows for one player
 *   rt_div .. rt_cvtw   CPU instructions that need more than one line of C
 *   main                start-up
 * Any game addresses in the comments are from SLUS-21767 v1.01. */
#define _GNU_SOURCE
#include "rt.h"
#include "plat.h"
#include <stdio.h>
#include <stdlib.h>
#include <fenv.h>
#include <xmmintrin.h>

/* guest memory: 32 MB main RAM (allocated in main), the 16 KB scratchpad, the countdown to the next rt_poll (rt.h RT_POLLAT) */
u8 *rt_ram;
u8 rt_spr[0x4000];
volatile int rt_poll_count = 4096;
int rt_verbose = 1;                 /* set from DDRX_VERBOSE in main (default off: logging slowed Windows) */

/* ------------------------------------------------------------ ELF loading
 * Copies the player's SLUS_217.67 PT_LOAD segments into guest RAM. */
static void load_elf(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "can't open %s\n", path); exit(1); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    u8 *d = malloc(n); if (fread(d, 1, n, f) != (size_t)n) exit(1); fclose(f);
    u32 phoff; u16 phnum; memcpy(&phoff, d + 28, 4); memcpy(&phnum, d + 44, 2);
    for (int i = 0; i < phnum; i++) {
        u32 h[8]; memcpy(h, d + phoff + 32 * i, 32);
        if (h[0] != 1) continue;
        u32 off = h[1], va = h[2], fs = h[4], ms = h[5];
        memset(rt_ram + (va & 0x1FFFFFF), 0, ms);
        memcpy(rt_ram + (va & 0x1FFFFFF), d + off, fs);
    }
    free(d);
}

/* ------------------------------------------------------------ indirect calls */
/* the recompiled C function for a game address (binary search in the sorted table from gen/funcs) */
static GuestFn find_fn(u32 a) {
    int lo = 0, hi = rt_fn_count - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (rt_fn_table[m].addr == a) return rt_fn_table[m].fn;
        if (rt_fn_table[m].addr < a) lo = m + 1; else hi = m - 1;
    }
    return 0;
}
/* A call into an overlay (code the game loaded from DATA0x.BIN): the overlay in memory says
 * which one it is - word 0 'MWo3', word 1 its id (header layout: recomp.py section 5). */
static GuestFn find_ovl_fn(u32 a) {
    for (int i = 0; i < rt_ovl_count; i++) {
        const OvlEntry *o = &rt_ovl_table[i];
        if (a < o->base || a >= o->end || MR32(o->base) != 0x336F574Du || MR32(o->base + 4) != o->id) continue;
        int lo = 0, hi = *o->count - 1;
        while (lo <= hi) { int m = (lo + hi) / 2; if (o->fns[m].addr == a) return o->fns[m].fn; if (o->fns[m].addr < a) lo = m + 1; else hi = m - 1; }
    }
    return 0;
}
/* jalr / jr through a register: run the recompiled function at that address (main program first, then a loaded overlay) */
void rt_call(Ctx *c, u32 addr) {
    GuestFn fn = find_fn(addr);
    if (!fn) fn = find_fn(addr & 0x0FFFFFFF);
    if (!fn) fn = find_ovl_fn(addr & 0x0FFFFFFF);
    if (!fn) {
        fprintf(stderr, "[rt] no recompiled function at %08X (ra=%08X)\n", addr, (u32)c->r[31]);
        exit(2);
    }
    fn(c);
}
/* PC options menu: "Unlock" (overrides.txt 'read unlock'): 1 = all songs, 2 = everything.
 * The save keeps one unlock byte per item at 0x52B999: songs 0-76, then the game's other
 * unlockable extras 77-126; low 3 bits = 1 means unlocked. With the option on, those bytes
 * read as unlocked. Only what the game reads changes; the save data in memory and on the
 * card stay as they are. */
const char *rt_iso_path = "";                          /* the disc image the game was started with (the song picker needs it) */
int rt_opt_unlock_all;
/* overrides.txt "read unlock": the value the game reads from its unlock flags (see the note above) */
u32 rt_read_unlock(u32 a, u32 v) {
    extern int rt_wheel_slot(u32);
    if (a >= 0x52B999u + 77 && a < 0x52B999u + 127)     /* the extras after the songs: only with "Everything" */
        return rt_opt_unlock_all >= 2 ? (v & ~7u) | 1u : v;
    if (a < 0x52B999u || a >= 0x52B999u + 77) return v;
    int w = rt_wheel_slot(a - 0x52B999u);                /* a converted pack: its songs show, the other slots are hidden */
    if (w >= 0) return (v & ~7u) | (w ? 1u : 0u);
    if (rt_opt_unlock_all) return (v & ~7u) | 1u;
    return v;
}
/* PC options menu: Autoplay (overrides.txt 'branch ap_...'). The game's own demo player
 * presses the steps; each step gets a judgment picked from its time (so it stays the same
 * every frame), in the shares set in the menu: MARVELOUS, PERFECT, GREAT, GOOD, MISS.
 * Judgment windows from the game's tables at 0x3E4880 / 0x3E48A0 (game time units):
 * MARVELOUS -2..+2, PERFECT -5..+6, GREAT -14..+13, GOOD -20..+19. The step is pressed
 * anywhere inside the GOOD window and the picked judgment is then written over the game's
 * (see below). Tested on Linux (15 steps): all-MARVELOUS 241,930 points, all-GREAT 110,140,
 * combo 15 both times. */
int rt_opt_autoplay;
int rt_opt_ap_share[5] = { 100, 0, 0, 0, 0 };          /* MARVELOUS, PERFECT, GREAT, GOOD, MISS (any numbers; used as shares) */
/* ---- one-panel shock arrows (mines) in converted songs
 * DDR X's chart loader (0x197100) marks a step as a shock arrow only when every panel of it is
 * set, writing a mark per panel at step +56..+63 (1 in singles, 2/3 for the two sides in
 * doubles); the judge (0x2FF494) and the drawing work per panel. The song converter
 * (songtools/sm2ddr.py, parse_notes "panel") writes each mine as an every-panel step and codes
 * its panel in the low 4 bits of the step's chart position (step +0): 0 = every panel,
 * 1-8 = that panel only, 15 = an ordinary jump on every panel. Here, once the chart is loaded,
 * the marks are cut down to that panel and the step's panel pattern (+4; patterns 0-7 are the
 * single panels, read from the pattern table at 0x5639B0) set to it. Only while a song wheel
 * is selected - the game's own charts are never touched. Steps: 72 bytes from 0x8D0FD4 per
 * player (player data 0x6EEF0 apart), ended by pattern -2. Called every frame from the step
 * input code (branch hook ap_human, 0x2FCC50); steps already done are skipped.
 * Tested on Linux: a one-panel shock arrow shows in its lane only and passes as O.K. */
static void shock_fixup(void) {
    extern int rt_wheel_active(void);
    if (!rt_wheel_active()) return;
    for (int pl = 0; pl < 2; pl++) {
        u32 base = 0x8D0FD4u + (u32)pl * 0x6EEF0u;
        for (int i = 0; i < (int)(0x6EEF0u / 72u); i++) {    /* up to the end marker; the bound is one player's whole data (6310 steps), only a guard -
                                                                before it was 4000, which a long chart could pass (found by a code review: a one-panel
                                                                shock arrow after step 4000 stayed on every panel) */
            u32 st = base + 72u * (u32)i;
            if ((s16)MR16(st + 4) == -2) break;
            if (!(MR32(st + 56) | MR32(st + 60))) continue;
            int n = 0; for (int k = 0; k < 8; k++) n += MR8(st + 56 + k) != 0;
            if (n != 4 && n != 8) continue;                   /* not a whole-row mark (or done already) */
            u32 code = MR32(st) & 15;
            if (code == 0) continue;                          /* a shock arrow on every panel */
            if (code == 15) { MW32(st + 56, 0); MW32(st + 60, 0); continue; }   /* a plain jump */
            int lane = (int)code - 1;
            if (lane >= n) continue;
            u8 v = MR8(st + 56 + lane);
            MW32(st + 56, 0); MW32(st + 60, 0); MW8(st + 56 + lane, v); MW16(st + 4, (u16)lane);
        }
    }
}

/* ---- the ghost (PC options menu "Ghost": Off / on the P2 side / on the P1 side).
 * Every chart a human player finishes, on either side, is recorded, three ways:
 *  - the judgment of each step, in step order (step data: 72 bytes per step from 0x8D0FD4,
 *    player 2's 0x6EEF0 further on, ended by pattern -2),
 *  - how early or late each step was hit (now - the step's time, in the game's 1/150 s, as
 *    the judge saw it - the number EARLY / LATE is shown from),
 *  - the player's arrows held down, as a list of changes against the song's time (so the run's
 *    freeze arrows - held to the end or let go of - and any shock arrows stepped on can be
 *    played back exactly).
 * A chart is known by a hash of its steps' patterns and times, so the same chart is found
 * again whatever wheel or slot it is in. The best run (EX score: MARVELOUS 3, PERFECT 2,
 * GREAT 1) is kept in ghosts\<hash>.ghost next to the game.
 * One best run per chart, whichever side it was played on (the same chart hashes the same on
 * both sides). With the option on, one side is the ghost (P2 when you play P1, or P1 when
 * you play P2): outside the songs the ghost's pad copies yours (so it joins with your START
 * and makes the same choices - pick VERSUS on the style screen). In the song the ghost's
 * side is played by the game's own demo player (as autoplay): each step is pressed
 * when it was in the best run and given that run's judgment, EARLY / LATE from that run;
 * its arrows are held down exactly as the best run's were at that point of the song, so freeze arrows
 * come out O.K. or N.G. as they did. (A ghost from before the timing / holds were recorded:
 * arrows held all the time, let go around shock arrows - every freeze O.K.)
 * No ghost for the chart yet: P2 plays it all MARVELOUS. */
int rt_opt_ghost;
#define GH_MAX 8192
#define GH_EV 16384                                         /* held-arrow changes kept per run (a long song with many freezes: a few thousand) */
#define STEP_BASE(p) (0x8D0FD4u + (u32)(p) * 0x6EEF0u)
typedef struct { u32 t; u8 m; } HoldEv;                     /* from song time t on, these arrows held (0xF0 bits, as the pad) */
typedef struct {
    u64 seen;                 /* VBlank of the last frame of play seen for this player */
    u32 hash, last_t; int n;  /* this chart: its hash, last step's time, number of steps */
    int recording, saved;     /* a human is playing it: the run is being recorded / has been saved */
    u8 rec[GH_MAX]; s8 recd[GH_MAX];   /* this run's judgments (4 = missed or not reached) and timings */
    HoldEv ev[GH_EV]; int nev; int lastm;   /* this run's held arrows */
    int have_ghost; u8 ghost[GH_MAX]; s8 ghostd[GH_MAX]; int has_timing;   /* player 2: the best run being replayed */
    HoldEv gev[GH_EV]; int gnev, gpos;
} Play;
static Play gp[2];
static u32 judge_now[2];                                  /* each player's "now" as the step judge last saw it (rt_enter_judge) */
static int ap_grade(u32 t);
/* ghost: fingerprint of player p's chart (pattern and time of every step); also gives the step count and last step time */
static u32 chart_hash(int p, int *n, u32 *last_t) {
    u32 h = 2166136261u; int i = 0; *last_t = 0;
    for (; i < GH_MAX; i++) {
        u32 st = STEP_BASE(p) + 72u * (u32)i; s16 ix = (s16)MR16(st + 4);
        if (ix == -2) break;
        u32 t = MR32(st + 8), v[2] = { (u32)(u16)ix, t };
        for (int k = 0; k < 8; k++) { h ^= ((u8 *)v)[k]; h *= 16777619u; }
        if (ix >= 0) *last_t = t;
    }
    *n = i; return h;
}
/* profiles (PC options menu, Profiles page): a name per side, "" = none. A player with a
 * profile keeps their ghosts in profiles\NAME\ghosts\ (their scores: wheels.c); with none,
 * ghosts\ as before. The ghost's side replays the best run of the profile on the other side. */
char rt_profile[2][24];
/* ghost: the folder player p's ghosts are kept in (the profile's, or "ghosts" with no profile) */
static const char *ghost_dir(int p) { static char d[2][64]; if (!rt_profile[p][0]) return "ghosts"; snprintf(d[p], sizeof d[p], "profiles/%s/ghosts", rt_profile[p]); return d[p]; }
/* ghost: the file for one chart */
static void ghost_path(int p, u32 hash, char *out, size_t n) { snprintf(out, n, "%s/%08X.ghost", ghost_dir(p), hash); }
/* ghost: EX score of a list of grades (MARVELOUS 3, PERFECT 2, GREAT 1) */
static int ex_of(const u8 *g, int n) { int ex = 0; for (int i = 0; i < n; i++) ex += g[i] == 0 ? 3 : g[i] == 1 ? 2 : g[i] == 2 ? 1 : 0; return ex; }
/* ghosts\<hash>.ghost:
 *   "DDRXGHO1", u32 steps, u32 EX score, a byte per step (0 MARVELOUS .. 4 missed)   - first version
 *   "DDRXGHO2", u32 steps, u32 EX score, u32 held-arrow changes, a byte per step (judgment),
 *               a byte per step (signed: now - step time, 1/150 s), then per change u32 song
 *               time + u8 arrows held */
static int ghost_load(int owner, u32 hash, int n, Play *q, int *ex) {   /* owner: whose ghosts (the side whose profile it is) */
    char path[96]; ghost_path(owner, hash, path, sizeof path);
    FILE *f = fopen(path, "rb"); if (!f) return 0;
    char m[8]; u32 hn[3] = { 0, 0, 0 }; int ok = fread(m, 1, 8, f) == 8, v2 = ok && !memcmp(m, "DDRXGHO2", 8);
    ok = ok && (v2 || !memcmp(m, "DDRXGHO1", 8)) && fread(hn, 4, v2 ? 3 : 2, f) == (size_t)(v2 ? 3 : 2) && (int)hn[0] == n && hn[2] <= GH_EV;
    if (ok && q) {
        ok = fread(q->ghost, 1, (size_t)n, f) == (size_t)n;
        q->has_timing = 0; q->gnev = 0; q->gpos = 0;
        if (ok && v2) {
            ok = fread(q->ghostd, 1, (size_t)n, f) == (size_t)n;
            for (u32 i = 0; ok && i < hn[2]; i++) { u8 b[5]; ok = fread(b, 1, 5, f) == 5; memcpy(&q->gev[i].t, b, 4); q->gev[i].m = b[4]; }
            if (ok) { q->has_timing = 1; q->gnev = (int)hn[2]; }
        }
    }
    fclose(f); if (ok && ex) *ex = (int)hn[1]; return ok;
}
#ifdef _WIN32
#include <direct.h>
#define MKDIR(d) _mkdir(d)
#else
#include <sys/stat.h>
#define MKDIR(d) mkdir(d, 0777)
#endif
static void ghost_finish(int p) {                         /* the run is over: keep it if it beats the saved one */
    Play *q = &gp[p];
    if (!q->recording || q->saved || q->n <= 0) return;
    q->saved = 1;
    int ex = ex_of(q->rec, q->n), old = -1;
    if (ghost_load(p, q->hash, q->n, 0, &old) && old >= ex) { fprintf(stderr, "[ghost] player %d: %d EX, the ghost's %d stays\n", p + 1, ex, old); return; }
    if (rt_profile[p][0]) { char d[64]; MKDIR("profiles"); snprintf(d, sizeof d, "profiles/%s", rt_profile[p]); MKDIR(d); }
    MKDIR(ghost_dir(p));
    char path[96], tp[104]; ghost_path(p, q->hash, path, sizeof path); snprintf(tp, sizeof tp, "%s.tmp", path);
    FILE *f = fopen(tp, "wb"); if (!f) return;
    u32 hn[3] = { (u32)q->n, (u32)ex, (u32)q->nev };
    int ok = fwrite("DDRXGHO2", 1, 8, f) == 8 && fwrite(hn, 4, 3, f) == 3 && fwrite(q->rec, 1, (size_t)q->n, f) == (size_t)q->n
          && fwrite(q->recd, 1, (size_t)q->n, f) == (size_t)q->n;
    for (int i = 0; ok && i < q->nev; i++) { u8 b[5]; memcpy(b, &q->ev[i].t, 4); b[4] = q->ev[i].m; ok = fwrite(b, 1, 5, f) == 5; }
    if (fclose(f) || !ok || !plat_replace_file(tp, path)) {   /* (put in place in one step: the old ghost stays until the new one is complete) */
        remove(tp); fprintf(stderr, "[ghost] SAVE FAILED: player %d's new best (%d EX) couldn't be saved to %s - the old ghost was kept\n", p + 1, ex, path); return; }
    fprintf(stderr, "[ghost] player %d%s%s: new best %d EX (was %d), %d held-arrow changes - saved %s\n", p + 1, rt_profile[p][0] ? ", profile " : "", rt_profile[p], ex, old, q->nev, path);
}
static int ghost_side(void) { return rt_opt_ghost == 2 ? 0 : 1; }   /* 1: the ghost on the P2 side (you play P1), 2: on the P1 side (you play P2) */
static int ghost_driven(int p) { return rt_opt_ghost && !rt_opt_autoplay && p == ghost_side(); }
/* a song is being played right now (either side's steps were judged in the last 10 V-blanks; 120 fps arrows) */
int rt_in_song(void) { extern u64 rt_vblank_count; for (int p = 0; p < 2; p++) if (gp[p].seen && rt_vblank_count - gp[p].seen <= 10) return 1; return 0; }
/* is player p played by the PC (autoplay, or the ghost's side)? */
static int demo_player(int p) { return rt_opt_autoplay || ghost_driven(p); }
/* which player a step record (address) belongs to */
static int step_player(u32 st) { return st >= STEP_BASE(1); }
/* a step record's number in player p's list (72 bytes each) */
static u32 step_index(int p, u32 st) { return (st - STEP_BASE(p)) / 72u; }
/* the judgment the demo player gives this step: the ghost's, or autoplay's */
static int demo_grade(u32 st) {
    int p = step_player(st);
    if (ghost_driven(p)) {
        if (!gp[p].have_ghost) return 0;
        u32 i = step_index(p, st);
        return i < (u32)gp[p].n ? gp[p].ghost[i] : 4;
    }
    return ap_grade(MR32(st + 8));
}
/* the ghost's timing for this step (now - step time, 1/150 s), or 0 when it has none */
static int ghost_timing(u32 st, int *have) {
    int p = step_player(st); u32 i = step_index(p, st);
    *have = ghost_driven(p) && gp[p].have_ghost && gp[p].has_timing && i < (u32)gp[p].n;
    return *have ? gp[p].ghostd[i] : 0;
}
static void stats_reset(int p, u32 t0, u32 t1);         /* timing breakdown (further down) */
static void stats_note(int p, u32 step, s32 d);
static void rt_stats_pads(u16 b);
extern u64 rt_stats_until;
static void cal_song_start(void), cal_frame(void), cal_step(void);   /* the phone test in a song (further down) */
/* every frame of play, per player (from ap_human): a new song starts after a gap; the run ends
 * a second after the last step */
static void play_tick(int p) {
    extern u64 rt_vblank_count;
    Play *q = &gp[p];
    if (p == 0) cal_frame();                              /* (the phone test's start pattern) */
    if (rt_vblank_count - q->seen > 30) {
        if (p == 0) cal_song_start();                     /* (before anything asks who is autoplay) */
        ghost_finish(p);
        q->hash = chart_hash(p, &q->n, &q->last_t);
        stats_reset(p, q->n ? MR32(STEP_BASE(p) + 8) : 0, q->last_t);   /* timing breakdown: a new song */
        rt_stats_until = 0;
        q->recording = !demo_player(p); q->saved = 0;     /* either side: one best run per chart, whoever plays it */
        memset(q->rec, 4, sizeof q->rec); memset(q->recd, 0, sizeof q->recd); q->nev = 0; q->lastm = -1;
        q->have_ghost = ghost_driven(p) && ghost_load(p ^ 1, q->hash, q->n, q, 0);   /* (the best run of the profile on your side) */
        if (ghost_driven(p)) fprintf(stderr, "[ghost] chart %08X (%d steps), ghost on the P%d side: %s\n", q->hash, q->n, p + 1,
                                     !q->have_ghost ? "no ghost yet - it plays it all MARVELOUS" : q->has_timing ? "replaying your best run (judgments, timing, held arrows)" : "replaying your best run (judgments only: an older ghost)");
    }
    q->seen = rt_vblank_count;
    if (q->recording && !q->saved && q->last_t && (s32)(judge_now[p] - q->last_t) > 150) ghost_finish(p);
}
static void ghost_record(int p, u32 st, int g, s32 d) {   /* el_judge: a human's step got judgment g, d = now - step time */
    Play *q = &gp[p];
    if (!q->recording || q->saved) return;
    u32 i = step_index(p, st);
    if (i < (u32)q->n && g >= 0 && g <= 4) { q->rec[i] = (u8)g; q->recd[i] = (s8)(d < -127 ? -127 : d > 127 ? 127 : d); }
}
/* iop.c, every VBlank, with both pads' buttons: what each pad gets on top of its own (and
 * where a human player's held arrows are recorded). The ghost's side, outside the songs:
 * the other side's buttons. In a song: the ghost's held arrows at this song time - or, for
 * an older ghost, all arrows, let go while a shock arrow of its own is within -6..+12 units
 * of now. */
static u16 ghost_side_pad(int g, u16 other) {
    extern u64 rt_vblank_count;
    Play *q = &gp[g];
    if (rt_vblank_count - q->seen > 10) return other;
    u32 now = judge_now[g];
    if (q->have_ghost && q->has_timing) {
        if (q->gpos > 0 && q->gpos <= q->gnev && (s32)(q->gev[q->gpos - 1].t - now) > 0) q->gpos = 0;   /* (time went back: a new song) */
        while (q->gpos < q->gnev && (s32)(q->gev[q->gpos].t - now) <= 0) q->gpos++;
        return q->gpos ? q->gev[q->gpos - 1].m : 0;
    }
    static u32 hint;                                       /* index near now, so the search stays short */
    if (hint >= (u32)q->n) hint = 0;
    while (hint > 0 && (s32)(MR32(STEP_BASE(g) + 72u * hint + 8) - now) > -6) hint--;
    for (u32 i = hint; i < (u32)q->n; i++) {
        u32 st = STEP_BASE(g) + 72u * i; s32 d = (s32)(MR32(st + 8) - now);
        if (d < -6) { hint = i; continue; }
        if (d > 12) break;
        if (MR32(st + 56) | MR32(st + 60)) return 0;
    }
    return 0x00F0;
}
/* ghost: called at each pad read (iop.c) - records the arrows held by the player, and gives the arrows the ghost holds (inj) for freeze arrows */
void rt_ghost_pads(const u16 b[2], u16 inj[2]) {
    extern u64 rt_vblank_count;
    inj[0] = inj[1] = 0;
    rt_stats_pads((u16)(b[0] | b[1]));                   /* (timing breakdown: a press on the results screen) */
    for (int p = 0; p < 2; p++) {                         /* a human playing: note changes in the arrows held */
        Play *r = &gp[p];
        if (!r->recording || r->saved || rt_vblank_count - r->seen > 10) continue;
        int m = b[p] & 0xF0;
        if (m != r->lastm && r->nev < GH_EV) { r->ev[r->nev].t = judge_now[p]; r->ev[r->nev].m = (u8)m; r->nev++; r->lastm = m; }
    }
    if (!rt_opt_ghost || rt_opt_autoplay) return;
    int g = ghost_side();
    inj[g] = ghost_side_pad(g, b[g ^ 1]);
}
/* autoplay hooks, each replaces one branch condition in the game's step input code 0x2FC5A0 (0 = not taken): 0x2FCC50 "is a human playing" -> no, so the demo player runs.
 * The player is in s2 there (the function's second argument; measured: 0 and 1 in versus). */
int rt_br_ap_human(Ctx *c, int cond) { int p = (int)(c->r[18] & 1); shock_fixup(); play_tick(p); return demo_player(p) ? 0 : cond; }
/* 0x2FCD30: the demo player's random "skip this step" -> never */
int rt_br_ap_skip(Ctx *c, int cond) { return demo_player((int)(c->r[18] & 1)) ? 0 : cond; }
/* 0x2FBADC: the demo player keeps freeze arrows held -> always */
int rt_br_ap_hold(Ctx *c, int cond) { (void)c; return rt_opt_autoplay ? 0 : cond; }
static int ap_grade(u32 t) {                             /* this step's judgment: 0 MARVELOUS .. 3 GOOD, 4 MISS (same pick every time for the same step) */
    int sum = 0; for (int i = 0; i < 5; i++) sum += rt_opt_ap_share[i] > 0 ? rt_opt_ap_share[i] : 0;
    if (sum <= 0) return 0;
    u32 h = ((t * 0x9E3779B1u) >> 16) % (u32)sum;
    int g = 0; for (int acc = 0; g < 5; g++) { acc += rt_opt_ap_share[g] > 0 ? rt_opt_ap_share[g] : 0; if ((int)h < acc) break; }
    return g > 4 ? 4 : g;
}
/* Press as soon as the step is 2 units away or closer (the MARVELOUS window), and also when
 * it has already gone by - the game's clock doesn't move the same amount every frame, so a
 * 5-unit window can be stepped over (seen on the player's PC: one missed step in a song).
 * The judgment the step should get is then written where the game has just decided it
 * (rt_br_el_judge below), so the shares come out as set whatever the frame timing was. */
int rt_br_ap_press(Ctx *c, int cond) {                   /* taken = don't press this frame */
    extern u64 rt_vblank_count;
    u32 st = (u32)c->r[17];                              /* s1: the step nearest to now that hasn't been judged yet */
    if (!demo_player(step_player(st))) return cond;
    /* Shock arrows: never step on them. A step's bytes +56..+63 are one per panel and are set
     * only on shock rows (the judge 0x2FF1C0 treats a set byte as a shock hit, 0x2FF494); in
     * the panel pattern table a shock row looks like an ordinary all-panel jump. Measured on
     * Linux: without this autoplay stepped on shock rows and got "Boo".
     * A shock arrow counts as "not judged yet" until it has gone by, so while it is the nearest
     * step it hid an arrow right next to it (a mine beside an arrow in the simfile) and that
     * arrow was missed (seen on Linux: one "Boo" in the test song). So when the nearest step
     * is a shock arrow, the steps around it are looked through for an ordinary one that is
     * due, and that one is pressed instead: s1 is pointed at it, which is what the game's
     * own search would have given without the shock arrow. */
    if (MR32(st + 56) | MR32(st + 60)) {
        u32 now = MR32((u32)c->r[16]), best = 0; s32 bestd = 0;
        u32 base = st >= 0x8D0FD4u + 0x6EEF0u ? 0x8D0FD4u + 0x6EEF0u : 0x8D0FD4u;   /* this player's first step */
        for (int k = -8; k <= 8; k++) {
            u32 s = st + (u32)(k * 72); if (!k || s < base) continue;
            s16 ix = (s16)MR16(s + 4);
            if (ix == -2) { if (k > 0) break; continue; }    /* the end of the chart */
            if (ix < 0 || MR32(s + 12) != 32000u || (MR32(s + 56) | MR32(s + 60))) continue;   /* 32000 = not judged yet (the game's own test, 0x2FCC88) */
            s32 d = (s32)(MR32(s + 8) - now);
            if (d > 2 || d < -19) continue;
            if (!best || (d < 0 ? -d : d) < (bestd < 0 ? -bestd : bestd)) { best = s; bestd = d; }
        }
        if (!best) return 1;
        st = best; c->r[17] = (u64)(s64)(s32)st;
    }
    u32 t = MR32(st + 8);                                /* the step's time */
    if (demo_grade(st) >= 4) return 1;                   /* MISS: never press it */
    s32 d = (s32)(t - MR32((u32)c->r[16]));              /* step time - now */
    if (!(d <= 2 && d >= -19)) return 1;                 /* -19: the late edge of the GOOD window */
    { int have, gd = ghost_timing(st, &have);            /* the ghost: pressed when the best run pressed it (now - step time = gd) */
      if (have) { if (gd < -19) gd = -19; if (gd > 2) gd = 2; if (d > -gd) return 1; } }   /* (d = step - now: wait until now >= step + gd) */
    /* Each step is pressed once only. The game keeps offering the same step for the next ~6
     * frames after it has been judged (measured on Linux: presses at d = 2, -2, -5, -10, -14,
     * -18 for one step), and those extra presses landed on the next arrow in the same column
     * when it was close behind - the 4-5 'EARLY Almost' per song in the player's video. */
    { static struct { u32 step, t, vb; } done[16]; static int pos; u32 vb = (u32)rt_vblank_count;
      for (int i = 0; i < 16; i++) if (done[i].step == st && done[i].t == t && vb - done[i].vb < 60) return 1;
      done[pos].step = st; done[pos].t = t; done[pos].vb = vb; pos = (pos + 1) & 15; }
    /* Pad lights (lights.c) for the panels pressed: the step's pattern (+4) is an entry in the
     * pattern table at 0x5639B0 (40 bytes; bytes 0-7 non-zero for each lane in it, lanes 0-3
     * left/down/up/right of the first pad, 4-7 of the second - measured from the table in a
     * song). The step belongs to player 2 when it is in player 2's step data (0x6EEF0 on).
     * Playing single, lanes 0-3 are the player's own pad; playing double (the byte the
     * centring option reads: 2 or 10) lanes 0-7 are both pads. Each press lights for 1/8 s. */
    { extern void rt_lights_flash(unsigned lights, int ms);
      s16 pat = (s16)MR16(st + 4); unsigned lanes = 0;
      if (pat >= 0 && pat < 64) for (int k = 0; k < 8; k++) if (MR8(0x5639B0u + 40u * (u32)pat + (u32)k)) lanes |= 1u << k;
      int player = st >= 0x8D0FD4u + 0x6EEF0u;
      u8 mode = MR8(0x8D0A00u + (u32)player * 0x6EEF0u + 570);
      if (!(mode == 2 || mode == 10)) lanes = (lanes & 15u) << (4 * player);
      if (lanes) rt_lights_flash(lanes, 125); }
    return 0;
}
/* PC options menu: EARLY / LATE on screen (overrides.txt 'branch el_judge'). The game judges
 * a step by where its time (step + 8) falls against now (s1, with the player's timing
 * offset) in the window tables: before the step = EARLY, after = LATE. gs.c draws the word
 * near the judgment for about 2/3 s. 0 off, 1 on except MARVELOUS, 2 on for every judgment. */
int rt_opt_earlylate = 1;
int rt_el_kind[2]; u64 rt_el_until[2];                   /* per player: 1 EARLY, 2 LATE; shown until this VBlank */
int rt_br_el_judge(Ctx *c, int cond) {                   /* not taken = the step was hit (grade 0-4) */
    if (cond) return cond;
    extern u64 rt_vblank_count;
    u32 sp = (u32)c->r[29]; int g = (int)MR32(sp + 416), p = (int)(MR32(sp + 492) & 1);
    u32 step = MR32(sp + 444);
    if (demo_player(p) && g >= 0 && g <= 3) {            /* autoplay / the ghost: the judgment chosen for this step (the game reads it back from sp+416) */
        int want = demo_grade(step);
        if (want <= 3) { g = want; MW32(sp + 416, (u32)g); }
    }
    s32 d = (s32)((u32)c->r[17] - MR32(step + 8));       /* now - step time: < 0 early, > 0 late */
    ghost_record(p, step, g, d);                         /* a human's run: noted for the ghost */
    if (g >= 0 && g <= 3) stats_note(p, step, d);        /* timing breakdown: every step that was hit */
    { int have, gd = ghost_timing(step, &have); if (have) d = gd; }   /* the ghost: EARLY / LATE as in the best run */
    if (!rt_opt_earlylate) return cond;
    if ((g == 0 && rt_opt_earlylate == 1) || d == 0) { rt_el_kind[p] = 0; return cond; }
    rt_el_kind[p] = d < 0 ? 1 : 2; rt_el_until[p] = rt_vblank_count + 40;
    return cond;
}
/* PC options menu: precise step timing (overrides.txt 'enter judge' and 'read judgenow').
 * The game looks at the pads once a frame, so a step counts as made when the frame after it
 * reads the pad: 0 - 16.7 ms after you really stepped, different every time - and the
 * MARVELOUS window is only 13.3 ms each way. The PC side (plat_win32.c) watches the pads
 * and keys about 1000 times a second on its own and notes when each arrow really went down;
 * when the game then reads a new press it also hands over how long ago that was
 * (rt_press_age, seconds, with the VBlank of that read). The judge (0x2FF1C0) loads "now"
 * at 0x2FF2D4 (lw a0,0(fp) - then adds the player's timing offset into s1); for a press read
 * this VBlank or the one before, "now" is moved back by that age, in the game's 1/150 s
 * units, rounded. So the step is judged where it was really made, give or take 3.3 ms
 * instead of the 0 - 16.7 ms late before. Not with autoplay (no real presses). */
int rt_opt_precise = 1;
double rt_press_age[2]; u64 rt_press_vb[2];               /* per pad: the newest new arrow press the game read, and when */
double rt_press_at[2], rt_read_at[2], rt_press_read[2];  /* per pad, on the PC's clock (s): when that press really went down; when the game last read the pad; the read that saw the press */
u32 rt_precise_n, rt_precise_units;                       /* presses moved, and by how many 1/150 s in all (lag check line) */
static int judge_player;
/* ---- Timing offset (Tab menu -> Timing; set by hand, by the tap test or from a song's average)
 * Every screen and sound system adds its own delay, so on one PC everything you step lands a
 * little late, on another a little early. The offset (milliseconds, + = you are judged that
 * much EARLIER than you stepped, for set-ups that make you late) moves the judge's "now" the
 * same way precise timing does, together with it: both are added up first and then rounded
 * to the game's 1/150 s units, so a 10 ms offset is not lost to rounding on its own.
 * What the rounding left over (judge_resid, in units) is kept for the timing breakdown.
 * Autoplay and the ghost are not moved. */
int rt_opt_offset_ms;                                     /* -200 .. 200 */
static double judge_resid[2];                             /* per player: (units really moved) - (units asked for) at the last judge call */
/* The step judge (0x2FF1C0) and the note it credits - KEEP THIS AS THE GAME DOES IT: it grades
 * every eligible note against one "now" and keeps the best grade; on a tie the first note
 * scanned stays (0x2FF6B0: replaced only when strictly better). Not "the nearest arrow" -
 * that would change which note is credited in fast repeated steps. Our hooks here only move
 * "now" once before the scan (rt_read_judgenow) and read or set the grade after the choice
 * is made (rt_br_el_judge); none of them picks the note. (Traced by a reviewer, checked.) */
void rt_enter_judge(Ctx *c) { judge_player = (int)(c->r[5] & 1); judge_now[judge_player] = MR32((u32)c->r[8]); judge_resid[judge_player] = 0; }   /* t0 (register 8): where the game keeps "now" */   /* a1: the player (the game keeps it at sp+492) */
u32 rt_read_judgenow(u32 a, u32 v) {
    (void)a;
    if (judge_player == 0 && rt_opt_autoplay) cal_step();  /* (the phone test: a mark on an autoplay step) */
    if (demo_player(judge_player)) return v;              /* (autoplay / the ghost: no real presses) */
    extern u64 rt_vblank_count;
    int p = judge_player;
    double age = -1;
    if (rt_opt_precise) {
        /* The newest press (the one that completed the step) is the one that went down last
         * on the PC's clock, and its age counts from the latest read of the player's pads -
         * the read this judgment comes from. Before, each pad's age counted from that pad's
         * own read, so in Double a press read the frame before (1 ms before its read) looked
         * newer than this frame's (15 ms before its read) and the step lost its correction
         * (2 units, 13 ms). Found by a code review; tested with the reviewer's case. */
        u8 mode = MR8(0x8D0A00u + (u32)p * 0x6EEF0u + 570);
        int dbl = mode == 2 || mode == 10;                /* double: both pads are this player's */
        double newest = -1, read = -1; int np = -1;
        for (int port = 0; port < 2; port++) {
            if (!dbl && port != p) continue;
            if (rt_read_at[port] > read) read = rt_read_at[port];
            if (!rt_press_vb[port] || rt_vblank_count - rt_press_vb[port] > 1) continue;
            if (rt_press_at[port] > newest) { newest = rt_press_at[port]; np = port; }
        }
        if (np >= 0) age = rt_press_age[np] + (read > rt_press_read[np] ? read - rt_press_read[np] : 0);   /* (its age at its read, plus the time since: exactly as before when that read is the latest) */
    }
    double pre = age > 0 ? age * 150.0 : 0; if (pre > 3) pre = 3;   /* precise timing's part, at most 3 units as before */
    double want = pre + rt_opt_offset_ms * 0.15;          /* units to move "now" back by (0.15 = 150 units a second / 1000 ms) */
    int sh = (int)(want < 0 ? want - 0.5 : want + 0.5);
    judge_resid[p] = sh - want;
    if (pre > 0) { int ps = (int)(pre + 0.5); if (ps) { rt_precise_n++; rt_precise_units += (u32)ps; } }   /* (lag checker's line: the precise part only) */
    return v - (u32)sh;
}
/* The judge's later reads of the time (overrides.txt: letting notes go when they are too late):
 * the timing offset only, the same whole units as the press judge's - so both agree when a
 * note stops being hittable. Autoplay / the ghost: as the game has it. */
u32 rt_read_latenow(u32 a, u32 v) {
    (void)a;
    if (demo_player(judge_player)) return v;
    double want = rt_opt_offset_ms * 0.15;
    int sh = (int)(want < 0 ? want - 0.5 : want + 0.5);
    return v - (u32)sh;
}
/* ---- Phone test in a song (Tab menu -> Timing -> "Phone test in a song"; songtools/camcal.py
 * measures the video). The menu's camera test flashes and clicks from the menu, beside the
 * game; this one does it inside a song, through the game's own pictures (gs.c cal_boxes) and
 * the game's own sound (spu2.c rt_spu_click) - what you really see and hear when you play.
 * Suggested by a review. Armed from the menu; the next song is played by autoplay (your
 * autoplay setting is put back when the next song starts or the test is turned off), and:
 *   - 3 s in, a start pattern: 3 marks 0.3 s apart (calibrate finds the test by it);
 *   - from 5 s in, a mark on autoplay's steps, at least 0.6 s apart, until 16 marks: the
 *     whole picture flashes white for 0.1 s and a click is added to the sound, both on the
 *     frame the game judges that step - so they leave the game together, and the video
 *     shows how far apart they reach you. Steps fall at all sorts of moments within a
 *     camera picture, so a normal-speed video still averages out to something useful.
 * Report only: it does not change the timing offset. */
static int cal_state;                                     /* 0 off, 1 armed (next song), 2 running, 3 done (autoplay put back at the next song) */
static int cal_old_auto, cal_marks, cal_sp; static u64 cal_t0, cal_last;   /* (cal_sp: start-pattern marks made) */
extern u64 rt_cal_flash_until; void rt_spu_click(void);
/* the menu: arm the test (1) or turn it off (0) */
void rt_cal_arm(int on) {
    if (on && cal_state == 3) { rt_opt_autoplay = cal_old_auto; cal_state = 0; }   /* (again after a test: autoplay back first) */
    if (on && cal_state == 0) { cal_state = 1; fprintf(stderr, "[cal] phone test armed: it runs in the next song (autoplay)\n"); }
    else if (!on && cal_state) { if (cal_state >= 2) rt_opt_autoplay = cal_old_auto; cal_state = 0; fprintf(stderr, "[cal] phone test off\n"); }
}
/* the autoplay setting to save in the settings file: yours, not the test's (while it has autoplay on) */
int rt_cal_autoplay_setting(void) { return cal_state >= 2 ? cal_old_auto : rt_opt_autoplay; }
/* for the menu: 0 off, 1 armed, 2 running, 3 done; marks made so far */
int rt_cal_status(int *marks) { *marks = cal_marks; return cal_state; }
/* one mark: flash and click together (see above) */
static void cal_mark(const char *what) {
    extern u64 rt_vblank_count;
    rt_cal_flash_until = rt_vblank_count + 6; rt_spu_click(); cal_last = rt_vblank_count;
    fprintf(stderr, "[cal] %s at %.2f s\n", what, (rt_vblank_count - cal_t0) / 60.0);
}
/* a song starts (play_tick, before anything asks who is autoplay) */
static void cal_song_start(void) {
    extern u64 rt_vblank_count;
    if (cal_state == 3) { rt_opt_autoplay = cal_old_auto; cal_state = 0; fprintf(stderr, "[cal] autoplay put back as it was\n"); }
    if (cal_state != 1) return;
    cal_old_auto = rt_opt_autoplay; rt_opt_autoplay = 1;
    cal_state = 2; cal_marks = 0; cal_sp = 0; cal_t0 = rt_vblank_count; cal_last = 0;
    fprintf(stderr, "[cal] phone test running in this song (autoplay on for it)\n");
}
/* every frame of the song (play_tick): the start pattern */
static void cal_frame(void) {
    extern u64 rt_vblank_count;
    if (cal_state != 2) return;
    u64 t = rt_vblank_count - cal_t0;
    if (cal_sp < 3 && t >= 180u + 18u * (u64)cal_sp) { cal_sp++; cal_mark(cal_sp == 1 ? "start pattern 1 of 3" : cal_sp == 2 ? "start pattern 2 of 3" : "start pattern 3 of 3"); }
}
/* an autoplay step is judged (rt_read_judgenow, player 1): a mark, if it is time for one */
static void cal_step(void) {
    extern u64 rt_vblank_count;
    if (cal_state != 2 || rt_vblank_count - cal_t0 < 300 || rt_vblank_count - cal_last < 36) return;
    char w[32]; snprintf(w, sizeof w, "mark %d of 16", ++cal_marks); cal_mark(w);
    if (cal_marks >= 16) { cal_state = 3; fprintf(stderr, "[cal] done - give the video to calibrate.bat (autoplay is put back at the next song)\n"); }
}
/* ---- Timing breakdown after a song (Tab menu -> Timing, on by default)
 * For each player who really played (not autoplay, not the ghost): how early or late every
 * step that was hit came, in milliseconds - the game's own measure (now - step time, in its
 * 1/150 s units, as judged: with the timing offset and precise timing applied) plus what the
 * rounding to units left over, so the average is finer than one unit (6.7 ms). Collected in
 * rt_br_el_judge, started afresh when a new song starts (play_tick), shown by gs.c
 * (stats_boxes) from when the game keeps its records after the song (rt_stats_show, called
 * from wheels.c rt_enter_rec - measured on a test run: the moment CLEARED comes up, about
 * 15 s before the results screen) until you press CROSS or START on the results screen
 * (rt_stats_pads: the first such press later than 16 s after it came up), the next song
 * starts, or 90 s have passed. Also written to the log. The Timing
 * page can add a song's average to the timing offset (rt_stats_avg). Misses are left out
 * (they have no timing). DDRX_STATSDEMO=1 (test): collect for autoplay too. */
int rt_opt_stats = 1;
u64 rt_stats_until;                                       /* gs.c: show the breakdown until this V-blank */
static u64 stats_from;                                    /* the V-blank it came up at */
typedef struct { int n; float ms[GH_MAX]; float pos[GH_MAX]; u32 t0, t1; int logged; } Stats;   /* per step hit: ms (- early, + late) and where in the song (0..1) */
static Stats stats[2];
static int stats_demo = -1;
/* a new song starts for player p: forget the last one's steps (t0 / t1: first and last step time, for the chart) */
unsigned rt_stats_serial;                                 /* counts songs started (the Timing page uses it to add a song's average only once) */
static void stats_reset(int p, u32 t0, u32 t1) { rt_stats_serial++; stats[p].n = 0; stats[p].t0 = t0; stats[p].t1 = t1 > t0 ? t1 : t0 + 1; stats[p].logged = 0; }
/* a step was hit: d = now - step time in units, as the game judged it */
static void stats_note(int p, u32 step, s32 d) {
    if (stats_demo < 0) stats_demo = getenv("DDRX_STATSDEMO") != 0;
    Stats *s = &stats[p];
    if ((demo_player(p) && !stats_demo) || s->n >= GH_MAX || d < -64 || d > 64) return;
    s->ms[s->n] = (float)((d + judge_resid[p]) * (1000.0 / 150.0));
    s->pos[s->n] = (float)((double)(MR32(step + 8) - s->t0) / (double)(s->t1 - s->t0));
    s->n++;
}
/* The last song's median timing in ms over both players' steps (the Timing page's "Use the last
 * song's median"); returns how many steps. The median, not the average: a few badly missed
 * steps don't pull it (suggested by a review). */
static int cmp_float(const void *a, const void *b) { float x = *(const float *)a, y = *(const float *)b; return (x > y) - (x < y); }
/* (the median itself: both players' steps sorted) */
int rt_stats_median(double *med) {
    static float all[2 * GH_MAX]; int n = 0;
    for (int p = 0; p < 2; p++) for (int i = 0; i < stats[p].n; i++) all[n++] = stats[p].ms[i];
    if (!n) { *med = 0; return 0; }
    qsort(all, (size_t)n, sizeof all[0], cmp_float);
    *med = n & 1 ? all[n / 2] : (all[n / 2 - 1] + all[n / 2]) / 2.0;
    return n;
}
/* player p's last song in numbers: steps hit (the answer), average and spread (standard deviation) in ms, how many early / late */
int rt_stats_sum(int p, double *avg, double *sd, int *early, int *late) {
    const Stats *s = &stats[p & 1]; double a = 0, v = 0; int e = 0, l = 0;
    for (int i = 0; i < s->n; i++) { a += s->ms[i]; if (s->ms[i] < 0) e++; else if (s->ms[i] > 0) l++; }
    if (s->n) a /= s->n;
    for (int i = 0; i < s->n; i++) v += (s->ms[i] - a) * (s->ms[i] - a);
    if (avg) *avg = a; if (sd) *sd = s->n ? sqrt(v / s->n) : 0; if (early) *early = e; if (late) *late = l;
    return s->n;
}
/* gs.c: step i of player p's last song (ms, place in the song 0..1); 0 when there is no such step */
int rt_stats_step(int p, int i, float *ms, float *pos) {
    const Stats *s = &stats[p & 1]; if (i < 0 || i >= s->n) return 0;
    *ms = s->ms[i]; *pos = s->pos[i]; return 1;
}
/* the song is over (the game is keeping its records): show the breakdown and write it to the log */
void rt_stats_show(void) {
    extern u64 rt_vblank_count; int any = 0;
    for (int p = 0; p < 2; p++) {
        double a, sd; int e, l, n = rt_stats_sum(p, &a, &sd, &e, &l);
        if (n < 1) continue;
        any = 1;
        if (!stats[p].logged) { stats[p].logged = 1;
            fprintf(stderr, "[timing] P%d: %d steps hit, on average %.1f ms %s (%d early, %d late, spread %.1f ms); timing offset in use %d ms\n", p + 1, n, fabs(a), a < 0 ? "early" : "late", e, l, sd, rt_opt_offset_ms); }
    }
    if (any && rt_opt_stats) { stats_from = rt_vblank_count; rt_stats_until = rt_vblank_count + 5400; }
}
/* every V-blank, with both pads' buttons: CROSS or START on the results screen takes the breakdown away half a second later */
static void rt_stats_pads(u16 b) {
    extern u64 rt_vblank_count;
    if (rt_vblank_count < rt_stats_until && rt_vblank_count > stats_from + 960 && (b & (0x4000 | 0x0008)) && rt_stats_until > rt_vblank_count + 30) rt_stats_until = rt_vblank_count + 30;
}
/* PC options menu: centre the arrows when one player plays single (overrides.txt 'read
 * center'). v is the player's side from the play screen setup: -1 left (player 1), +1 right
 * (player 2). Per player byte at 0x8D0A00 + player * 0x6EEF0 + 570: 1 = playing single,
 * 0 = not playing, 2 / 10 = double (read from the game's checks in 0x2F5B50; measured: 1 / 0
 * with only player 1 in). The side reads 0 (the middle, as in double play) when this player
 * plays single and the other player isn't playing. */
int rt_opt_center;
u32 rt_read_center(u32 a, u32 v) {
    (void)a;
    if (!rt_opt_center || (v != 0xFFFFFFFFu && v != 1u)) return v;
    int me = v == 1u, other = !me;
    if (MR8(0x8D0A00u + me * 0x6EEF0u + 570) == 1 && MR8(0x8D0A00u + other * 0x6EEF0u + 570) == 0) return 0;
    return v;
}
/* the three ways recompiled code stops the program: running past the end of a function, a BREAK instruction, an instruction recomp.py doesn't know */
void rt_fell_off(Ctx *c, u32 addr) {
    fprintf(stderr, "[rt] ran off the end of code at %08X\n", addr); exit(2);
}
/* the game hit a BREAK or an instruction we never expected - stop loudly rather than limp on */
void rt_break(Ctx *c, u32 pc) { fprintf(stderr, "[rt] break at %08X\n", pc); exit(3); }
/* an instruction the recompiler had no translation for: stop with its word and address */
void rt_unknown(Ctx *c, u32 w, u32 pc) {
    fprintf(stderr, "[rt] unknown instruction %08X at %08X\n", w, pc); exit(3);
}

/* ------------------------------------------------------------ integer helpers */
/* DIV / DIV1: quotient to LO, remainder to HI (p1: the EE's second pair LO1/HI1); results for /0 and overflow as on the real CPU */
void rt_div(Ctx *c, s32 a, s32 b, int p1) {
    s32 q, r;
    if (b == 0) { q = a < 0 ? 1 : -1; r = a; }
    else if (a == (s32)0x80000000 && b == -1) { q = a; r = 0; }
    else { q = a / b; r = a % b; }
    if (p1) { c->lo1 = (u64)(s64)q; c->hi1 = (u64)(s64)r; } else { c->lo = (u64)(s64)q; c->hi = (u64)(s64)r; }
}
/* DIVU / DIVU1 (unsigned) */
void rt_divu(Ctx *c, u32 a, u32 b, int p1) {
    u32 q, r;
    if (b == 0) { q = 0xFFFFFFFF; r = a; } else { q = a / b; r = a % b; }
    if (p1) { c->lo1 = (u64)(s64)(s32)q; c->hi1 = (u64)(s64)(s32)r; } else { c->lo = (u64)(s64)(s32)q; c->hi = (u64)(s64)(s32)r; }
}
/* write a register, except r0 which is always 0 */
#define SET(rt, v) do { if (rt) c->r[rt] = (v); } while (0)
/* LQ / SQ: load / store a 128-bit register (address rounded down to 16) */
void rt_lq(Ctx *c, int rt, u32 a) { a &= ~15u; if (rt) { c->r[rt] = MR64(a); c->rh[rt] = MR64(a + 8); } }
/* SQ: store a 128-bit register */
void rt_sq(Ctx *c, int rt, u32 a) { a &= ~15u; MW64(a, rt ? c->r[rt] : 0); MW64(a + 8, rt ? c->rh[rt] : 0); }
/* unaligned word/doubleword pieces (little-endian MIPS rules). The game mostly hits these in memcpy-style code. */
void rt_lwl(Ctx *c, int rt, u32 a) {
    u32 sh = (a & 3) * 8, m = MR32(a & ~3u);
    u32 keep = sh == 24 ? 0 : (0x00FFFFFFu >> sh);
    u32 v = ((u32)c->r[rt] & keep) | (m << (24 - sh));
    SET(rt, (u64)(s64)(s32)v);
}
/* ...and the right-hand halves plus the 64-bit versions. Each one only touches its own end of the word. */
void rt_lwr(Ctx *c, int rt, u32 a) {
    u32 sh = (a & 3) * 8, m = MR32(a & ~3u);
    u32 keep = sh == 0 ? 0 : (0xFFFFFF00u << (24 - sh));
    u32 v = ((u32)c->r[rt] & keep) | (m >> sh);
    if (sh == 0) SET(rt, (u64)(s64)(s32)v); else SET(rt, (c->r[rt] & 0xFFFFFFFF00000000ull) | v);
}
/* LDL / LDR / SWL / SWR / SDL / SDR: the MIPS unaligned load and store halves (which bytes are kept depends on the address's low bits) */
void rt_ldl(Ctx *c, int rt, u32 a) {
    u32 sh = (a & 7) * 8; u64 m = MR64(a & ~7u);
    u64 keep = sh == 56 ? 0 : (0x00FFFFFFFFFFFFFFull >> sh);
    SET(rt, (c->r[rt] & keep) | (m << (56 - sh)));
}
/* LDR: the low part of an unaligned 64-bit load */
void rt_ldr(Ctx *c, int rt, u32 a) {
    u32 sh = (a & 7) * 8; u64 m = MR64(a & ~7u);
    u64 keep = sh == 0 ? 0 : (0xFFFFFFFFFFFFFF00ull << (56 - sh));
    SET(rt, (c->r[rt] & keep) | (m >> sh));
}
/* SWL: the high part of an unaligned 32-bit store */
void rt_swl(Ctx *c, int rt, u32 a) {
    u32 sh = (a & 3) * 8, m = MR32(a & ~3u), v = (u32)c->r[rt];
    u32 keep = sh == 24 ? 0 : (0xFFFFFF00u << sh);
    MW32(a & ~3u, (m & keep) | (v >> (24 - sh)));
}
/* SWR: the low part of an unaligned 32-bit store */
void rt_swr(Ctx *c, int rt, u32 a) {
    u32 sh = (a & 3) * 8, m = MR32(a & ~3u), v = (u32)c->r[rt];
    u32 keep = sh == 0 ? 0 : (0x00FFFFFFu >> (24 - sh));
    MW32(a & ~3u, (m & keep) | (v << sh));
}
/* SDL: the high part of an unaligned 64-bit store */
void rt_sdl(Ctx *c, int rt, u32 a) {
    u32 sh = (a & 7) * 8; u64 m = MR64(a & ~7u), v = c->r[rt];
    u64 keep = sh == 56 ? 0 : (0xFFFFFFFFFFFFFF00ull << sh);
    MW64(a & ~7u, (m & keep) | (v >> (56 - sh)));
}
/* SDR: the low part of an unaligned 64-bit store */
void rt_sdr(Ctx *c, int rt, u32 a) {
    u32 sh = (a & 7) * 8; u64 m = MR64(a & ~7u), v = c->r[rt];
    u64 keep = sh == 0 ? 0 : (0x00FFFFFFFFFFFFFFull >> (56 - sh));
    MW64(a & ~7u, (m & keep) | (v << sh));
}

/* ------------------------------------------------------------ FPU helpers */
/* DIV.S: /0 gives the largest float with the right sign and sets the divide flags, as the EE does (no infinities) */
float rt_fdiv(Ctx *c, float a, float b) {
    if (b == 0.0f) { c->fcr31 |= 0x30000; return (signbit(a) ^ signbit(b)) ? -3.4028235e38f : 3.4028235e38f; }
    return fclamp(a / b);
}
s32 rt_cvtw(float x) {           /* the EE truncates toward zero and saturates */
    if (x >= 2147483647.0f) return 0x7FFFFFFF;
    if (x <= -2147483648.0f) return (s32)0x80000000;
    return (s32)x;
}

/* ------------------------------------------------------------ main */
/* ---- start-up: options from the environment, disc, window + sound, program, wheels, hardware, then the game's entry point */
void rt_kernel_start(Ctx *c);   /* kernel.c */
void rt_hw_init(void);          /* hw.c */
#include <stdarg.h>
/* test aid: rt_trace(...) lines from VBlank DDRX_TRACE on, at most DDRX_TRACEMAX of them */
int rt_trace_on = -1;
/* write one trace line (see the note above) */
void rt_trace(const char *fmt, ...) {
    extern u64 rt_vblank_count; static long from = -1; static int n;
    if (from < 0) { const char *e = getenv("DDRX_TRACE"); from = e ? atol(e) : 0x7FFFFFFF; }
    static long max = -1; if (max < 0) { const char *e = getenv("DDRX_TRACEMAX"); max = e ? atol(e) : 4000; }
    if ((long)rt_vblank_count < from || n >= max) return;
    n++;
    extern double plat_time(void); static double t0; double t = plat_time(); if (!t0) t0 = t;
    fprintf(stderr, "[t %llu %.4f] ", (unsigned long long)rt_vblank_count, t - t0);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fputc('\n', stderr);
}
/* seconds spent per area (the list is in rt.h); gs.c prints them in log.txt */
double rt_prof[8];
/* the clock the time-per-area sums use */
double rt_prof_now(void) { extern double plat_time(void); return plat_time(); }
/* getenv once per name (looked up by the string's address first, then by text) */
const char *rt_env(const char *name) {
    static struct { const char *key; const char *val; } c[64]; static int n;
    for (int i = 0; i < n; i++) if (c[i].key == name) return c[i].val;
    for (int i = 0; i < n; i++) if (!strcmp(c[i].key, name)) return c[i].val;
    const char *v = getenv(name);
    if (n < 64) { c[n].key = name; c[n].val = v; n++; }
    return v;
}
/* start-up: read the test/env switches, load the program, then hand over to the game's entry point */
int main(int argc, char **argv) {
    { const char *e = getenv("DDRX_AUTOPLAY");   /* same as the PC options menu's Autoplay: "1" = all MARVELOUS, or 5 shares "M,P,GR,GO,MISS" */
      if (e && *e && strcmp(e, "0")) { rt_opt_autoplay = 1; int v[5]; if (sscanf(e, "%d,%d,%d,%d,%d", &v[0], &v[1], &v[2], &v[3], &v[4]) == 5) for (int k = 0; k < 5; k++) rt_opt_ap_share[k] = v[k]; } }
    { const char *e = getenv("DDRX_EARLYLATE"); if (e) rt_opt_earlylate = atoi(e); }   /* 0 off, 1 on (not MARVELOUS), 2 all */
    { const char *e = getenv("DDRX_CENTER"); if (e && *e == '1') rt_opt_center = 1; }   /* same as the PC options menu's "Centre arrows (1 player)" */
    { const char *e = getenv("DDRX_GHOST"); if (e && (*e == '1' || *e == '2')) rt_opt_ghost = *e - '0'; }   /* same as the PC options menu's "Ghost": 1 on the P2 side, 2 on the P1 side */
    { const char *e = getenv("DDRX_PRECISE"); if (e) rt_opt_precise = *e == '1'; }
    { extern int rt_opt_hz120; const char *e = getenv("DDRX_HZ120"); if (e) rt_opt_hz120 = *e == '1'; }
    { const char *e = getenv("DDRX_OFFSET"); if (e) rt_opt_offset_ms = atoi(e); }   /* same as the Timing page's offset (ms) */
    { extern int rt_opt_vidsmooth; const char *e = getenv("DDRX_VIDSMOOTH"); if (e) rt_opt_vidsmooth = *e != '0'; }   /* same as "Video smoothing" */   /* same as "Arrows at 120 fps" */      /* same as "Precise step timing" */
    for (int i = 0; i < 2; i++) { char nm[16]; snprintf(nm, sizeof nm, "DDRX_PROFILE%d", i + 1); const char *e = getenv(nm); if (e) snprintf(rt_profile[i], sizeof rt_profile[i], "%s", e); }   /* tests: a profile per side */
    { const char *e = getenv("DDRX_UNLOCKALL"); if (e && (*e == '1' || *e == '2')) rt_opt_unlock_all = *e - '0'; }   /* same as the PC options menu's "Unlock": 1 = songs, 2 = everything */
    /* DDRX_FPCHOP=1 (test): round float maths toward zero and treat tiny (denormal) numbers as
     * zero, the way the PS2's FPU and VUs do (PCSX2 does the same by default). Applies to this
     * thread, where the game's code, VU1 and the drawing run. */
    { const char *e = getenv("DDRX_FPCHOP"); if (e && *e == '1') { fesetround(FE_TOWARDZERO); _mm_setcsr(_mm_getcsr() | 0x8040); fprintf(stderr, "[rt] float rounding: toward zero, denormals off (DDRX_FPCHOP)\n"); } }
    { const char *v = getenv("DDRX_VERBOSE"); rt_verbose = v && *v && *v != '0'; }
    if (argc < 3) { fprintf(stderr, "usage: %s path/to/SLUS_217.67 path/to/DDRX.iso\n", argv[0]); return 1; }
    extern void rt_cdvd_open(const char *); rt_cdvd_open(argv[2]);
    rt_iso_path = argv[2];
    rt_ram = calloc(1, 0x02000000);                    /* the PS2's 32 MB of main memory */
    if (!rt_ram) { fprintf(stderr, "out of memory (32 MB for the game)\n"); return 1; }
    { extern void plat_init(const char *, int, int); extern void plat_audio_init(int);
      plat_init("Dance Dance Revolution X (recomp)", 640, 448); plat_audio_init(48000); }
    { extern int rt_gs_replay(void); if (rt_gs_replay()) return 0; }   /* test tool (gs.c) */
    load_elf(argv[1]);
    { extern void rt_wheel_boot(void); rt_wheel_boot(); }   /* extra song wheels: DDRX_WHEEL=n or the saved choice */
    rt_hw_init();
    Ctx *c = calloc(1, sizeof(Ctx));
    rt_kernel_start(c);
    fprintf(stderr, "[rt] game entry %08X\n", rt_entry);
    rt_call(c, rt_entry);
    fprintf(stderr, "[rt] game returned\n");
    return 0;
}
