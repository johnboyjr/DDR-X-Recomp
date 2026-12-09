#!/usr/bin/env python3
"""DDR X recomp - turn StepMania song packs into extra song wheels.

    py ddrx_wheels.py build  GAME.iso  PACK.zip|FOLDER  wheels_dir  [--name NAME] [--shock panel|all|any|ignore]
    py ddrx_wheels.py scan   GAME.iso  songs_dir  wheels_dir      (every new zip/folder in songs_dir)

A wheel is one file (wheels/NAME.ddrxwheel). It holds only what differs from the
player's own disc: the converted charts, banners and title cards, the song table
changes, and the converted music. The disc image is never changed; the game (rt/wheels.c)
reads through the wheel file when that wheel is selected (F2 in the game).

How a pack turns into a wheel, step by step:
  1. SONGS   every .sm/.ssc in the pack, in name order. DDR X has 77 song slots; slots
             50 and 51 are skipped (the game hides them: they are the two language
             versions of SUNKiSS DROP), so one wheel holds up to 75 songs. A bigger
             pack is split into "NAME (2)", "NAME (3)" ...
  2. CONVERT charts, audio, banner and title card with the DDR X Song Swap converter
             (ddrx_converter.py / sn2.py / sm2ddr.py, next to this file), exactly as when it
             makes a patched disc - but the result goes to the wheel file, not to an ISO.
             Mines become shock arrows on their own panel (see SHOCK_DEFAULT below), and
             a simfile's own background video is converted to the game's video format
             (see "background videos" below; every song in a wheel can have one).
  3. WRITE   - disc sectors that changed (the two packs mdb/csq_all.bin and
               mdb/music_dt.bin keep their place and size; music that grew is put in
               sectors past the end of the disc, as the converter does),
             - the changes to the game's program data (song table: BPM, difficulty
               ratings; file table: where each music file now is) as memory patches,
             - where the two packs are, so the game can refresh its copies in memory.
             Converted videos are disc sectors too (in the place of one of the game's 19
             videos, or past the end of the disc), with the song record and the game's
             video start table pointed at them, and - since the game only has 19 video
             files - a list of where each song's video is, so the game can point a video
             file at the right one as the song starts (version 2).

File layout (little-endian), version 4 (3: without "keys"; 2: also without "names"; 1: also without "videos"):
  "DDRXWHL1", u32 version, u32 songs, u32 runs, u32 rams, u32 blobs, char name[64]
  [version 2: u32 videos]
  songs x { u16 slot, char title[62] }
  runs  x { u32 lsn, u32 sectors, u64 file offset }            changed disc sectors
  rams  x { u32 address, u32 length, u64 new bytes, u64 stock bytes }
  blobs x { u32 lsn, u32 length }                              the two packs kept in memory
  videos x { u32 song record address, u32 file-table entry address, u32 sector, u32 size, u32 checksum }
                                                                 [version 2] each video song's video
  names x { char title[96], char search[96] }                  [version 3] per song, in the songs' order,
             UTF-8 (cut at a whole character, zero-filled): the title as the song file has it (the
             title[62] above is plain ASCII, "?" for anything else), and a second name for Find a song
             - the song file's #TITLETRANSLIT, or, when there is none and the title isn't plain ASCII,
             the song's folder name - "" when there is nothing more to search by
  keys  x { u32 song key }                                     [version 4] per song, in the songs' order:
             a checksum (CRC-32, never 0) of the song's folder path inside the pack, so a song is
             known again when the pack is rebuilt (it keeps its slot) and its scores follow it
             (the game keeps the keys in the scores files: rt/wheels.c)
  data
"""
from __future__ import annotations

import argparse
import bisect
import math
import struct
import re
import subprocess
import sys
import threading
import tempfile
import zipfile

import numpy as np
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import ddrx_converter as dc     # noqa: E402
import sm2ddr                   # noqa: E402
import sn2                      # noqa: E402
from discfolder import open_disc   # noqa: E402

SECTOR = 2048
SKIP_SLOTS = {50, 51}            # hidden by the game (music wheel list builder, 0x1B2910)
ELF_FILE_OFF, ELF_ADDR = 0x100, 0x100000   # SLUS_217.67: file offset 0x100 is loaded at 0x100000
MAGIC = b"DDRXWHL1"


def song_key(rel: str) -> int:
    """A song's key: CRC-32 of its folder path inside the pack (lower case, "/"), never 0."""
    import zlib
    return zlib.crc32(rel.replace("\\", "/").lower().encode("utf-8")) or 1


def read_wheel_songs(path: Path) -> list:
    """The songs of a wheel file: [(slot, ascii title, UTF-8 title or None, key or None)] in
    file order (version 3 adds the UTF-8 title, 4 the key). [] if it can't be read."""
    try:
        with open(path, "rb") as f:
            h = f.read(92)
            if len(h) < 92 or h[:8] != MAGIC:
                return []
            ver, n, nruns, nrams, nblobs = struct.unpack_from("<5I", h, 8)
            nvid = struct.unpack("<I", f.read(4))[0] if ver >= 2 else 0
            songs = []
            for _ in range(n):
                e = f.read(64)
                songs.append([struct.unpack_from("<H", e)[0], e[2:].split(b"\0")[0].decode("ascii", "replace"), None, None])
            f.seek(92 + (4 if ver >= 2 else 0) + n * 64 + nruns * 16 + nrams * 24 + nblobs * 8 + nvid * 20)
            if ver >= 3:
                for s in songs:
                    b = f.read(192)
                    s[2] = b[:96].split(b"\0")[0].decode("utf-8", "replace")
            if ver >= 4:
                for s in songs:
                    s[3] = struct.unpack("<I", f.read(4))[0]
            return [tuple(s) for s in songs]
    except (OSError, struct.error):
        return []


def utf8_field(text: str, size: int) -> bytes:
    """text as UTF-8 in a zero-filled field of size bytes, cut at a whole character (room for the end zero)."""
    b = text.encode("utf-8")[:size - 1]
    return b.decode("utf-8", "ignore").encode("utf-8").ljust(size, b"\0")


class SparseDisc:
    """Stands in for the copied ISO the converter writes into: remembers the writes."""

    # the disc image is only opened for reading; every write goes into self.sectors
    def __init__(self, iso_path: Path):
        self.base = open_disc(iso_path)              # the .iso, or the folder install.py made
        self.base.seek(0, 2)
        self.base_size = self.base.tell()
        self.sectors: dict[int, bytearray] = {}
        self.pos = 0
        self.end = self.base_size

    # file-like seek / tell, so sn2.Placer can use this where it would use a real disc image
    def seek(self, off, whence=0):
        self.pos = off if whence == 0 else (self.pos + off if whence == 1 else self.end + off)
        return self.pos

    def tell(self):
        return self.pos

    # the changeable copy of sector n (made from the disc's sector the first time it is touched)
    def _sector(self, n):
        s = self.sectors.get(n)
        if s is None:
            s = bytearray(SECTOR)
            if (n + 1) * SECTOR <= self.base_size:
                self.base.seek(n * SECTOR)
                s[:] = self.base.read(SECTOR)
            self.sectors[n] = s
        return s

    # write at the current position, sector by sector, into the kept copies
    def write(self, data):
        data = bytes(data)
        if self.pos >= self.base_size and not any(data):        # zero fill past the end: sectors never written stay unstored (zero anyway),
            first, last = self.pos // SECTOR, (self.pos + len(data) - 1) // SECTOR   # but ones already written get the zeros
            for n in [k for k in self.sectors if first <= k <= last] if data else []:  # (before, an earlier write there was kept)
                a, b = max(self.pos, n * SECTOR), min(self.pos + len(data), (n + 1) * SECTOR)
                self.sectors[n][a - n * SECTOR:b - n * SECTOR] = bytes(b - a)
            self.pos += len(data)
            self.end = max(self.end, self.pos)
            return len(data)
        off, done = self.pos, 0
        while done < len(data):
            n, o = divmod(off + done, SECTOR)
            take = min(SECTOR - o, len(data) - done)
            self._sector(n)[o:o + take] = data[done:done + take]
            done += take
        self.pos += len(data)
        self.end = max(self.end, self.pos)
        return len(data)

    def changed_runs(self):
        """[(first sector, bytes)] for sectors that differ from the disc."""
        keep = []
        for n in sorted(self.sectors):
            cur = bytes(self.sectors[n])
            if (n + 1) * SECTOR <= self.base_size:
                self.base.seek(n * SECTOR)
                if self.base.read(SECTOR) == cur:
                    continue
            elif not any(cur):
                continue
            keep.append((n, cur))
        runs = []
        for n, cur in keep:
            if runs and runs[-1][0] + len(runs[-1][1]) // SECTOR == n:
                runs[-1][1].extend(cur)
            else:
                runs.append((n, bytearray(cur)))
        return runs


# ---------------------------------------------------------------- shock arrows (mines)
# DDR X stores a shock arrow as a step on every panel of the row (0x0F in singles, 0xFF in
# doubles); the game's own charts have them only in the Challenge charts of 10 songs, and
# exactly those 10 song records have bit 0x40000000 set in the flags at +48 (read from the 77
# stock records; what the game uses the bit for was not found - shock arrows showed and were
# judged in a Linux test without it - it is set the same way to match the stock songs).
# The game's own charts only ever have whole-row shock arrows, but it keeps a shock mark per
# panel on every loaded step (+56..+63) and draws and judges each panel on its own (tested on
# Linux: a one-panel shock arrow shows in its own lane alone). So by default ("panel") every
# mine becomes a shock arrow on its own panel: the converter codes the panel into the step's
# position (sm2ddr.parse_notes) and the recomp marks only that panel when the chart is loaded
# (rt.c, shock_fixup). Other modes: "all" - only rows with a mine on every panel, "any" -
# every row with a mine becomes a whole-row shock arrow, "ignore" - mines left out.
SHOCK_DEFAULT = "panel"
SHOCK_FLAG = 0x40000000


# does a converted chart contain a shock arrow (an every-panel step that isn't one of the coded plain jumps)
def chart_has_shock(chart: bytes, shock_mode=SHOCK_DEFAULT) -> bool:
    for c in sm2ddr.read_ssq(chart):
        if c["kind"] == 3:
            full = 0x0F if (c["p2"] & 0xFF) == 20 else 0xFF          # style 20 = single, 24 = double
            for o, st in zip(c["offsets"], c["steps"]):
                if st == full and not (shock_mode == "panel" and o & 15 == sm2ddr.SHOCK_CODE_JUMP):
                    return True
    return False


# ---------------------------------------------------------------- groove radar
# The song record holds the radar: 5 values x 9 charts of u16 at +52 (value v of chart k at
# +52 + v * 18 + k * 2; read by the game at 0x1B8CC0). Charts k: 0-3 single Basic, Difficult,
# Expert, Challenge; 4-7 double the same; 8 single Beginner (from the game's style/difficulty
# tables at 0x38E3F0 / 0x38E410). Values v, matched against the game's own 568 charts:
#   0 voltage  most steps in any 4 beats x average BPM / 4        (507 of 568 exact)
#   1 stream   steps per minute                                   (561 of 568 exact)
#   2 air      jumps per minute                                   (567 of 568 exact)
#   3 chaos    off-beat steps per minute, weighted by how fine they are (an approximation:
#              fitted to the game's values, typically within ~35 of them; the game's own
#              formula is unknown)
#   4 freeze   share of the song's beats with a freeze held, x 10000   (449 of 568 exact)
# "Per minute" and "the song's beats" run between the chart's start and end events (codes
# 0x0202 and 0x0302 in the event chunk); a jump is a row of 2+ panels; shock arrows don't count.
RADAR_CHART = {(0x14, 1): 0, (0x14, 2): 1, (0x14, 3): 2, (0x14, 6): 3,
               (0x18, 1): 4, (0x18, 2): 5, (0x18, 3): 6, (0x18, 6): 7, (0x14, 4): 8}
CHAOS_WEIGHT = {512: 3.66, 341: 3.66, 256: 32.2, 170: 32.2, 128: 373.6, 85: 373.6, 64: 373.6}   # per step, by the finest beat division it sits on


def groove_radar(chart: bytes, shock_mode=SHOCK_DEFAULT) -> dict:
    """A converted chart's radar values: {chart number (see above): [voltage, stream, air, chaos, freeze]}."""
    chunks = sm2ddr.read_ssq(chart)
    tempo = next((c for c in chunks if c["kind"] == 1), None)
    events = next((c for c in chunks if c["kind"] == 2), None)
    if not tempo or not events or len(tempo["offsets"]) < 2:
        return {}
    offs, ticks, tps = tempo["offsets"], tempo["ticks"], tempo["p2"] or 1

    # chart position -> seconds into the song, using the tempo chunk
    def seconds(o):
        k = max(0, min(len(offs) - 2, bisect.bisect_right(offs, o) - 1))
        o0, o1, t0, t1 = offs[k], offs[k + 1], ticks[k], ticks[k + 1]
        return (t0 + (t1 - t0) * (o - o0) / (o1 - o0)) / tps if o1 != o0 else t0 / tps
    ev = dict(zip(events["codes"], events["offsets"]))
    if 0x0202 not in ev or 0x0302 not in ev:
        return {}
    start, end = ev[0x0202], ev[0x0302]
    length = seconds(end) - seconds(start)
    if length <= 0:
        return {}
    bpm = (end - start) / 1024 / length * 60
    out = {}
    for c in chunks:
        if c["kind"] != 3:
            continue
        k = RADAR_CHART.get((c["p2"] & 0xFF, c["p2"] >> 8))
        if k is None:
            continue
        full = 0x0F if (c["p2"] & 0xFF) == 0x14 else 0xFF
        rows, held, ends, last = [], [], 0, {}
        for o, st in zip(c["offsets"], c["steps"]):
            if st == 0:                                        # a freeze end: its panels are in "extra"
                panels = c["extra"][2 * ends] if 2 * ends < len(c["extra"]) else 0
                ends += 1
                for b in range(8):
                    if panels >> b & 1 and b in last:
                        held.append((last[b], o))
                continue
            if st == full and not (shock_mode == "panel" and o & 15 == sm2ddr.SHOCK_CODE_JUMP):
                continue                                       # a shock arrow
            rows.append((o, st))
            for b in range(8):
                if st >> b & 1:
                    last[b] = o
        if not rows:
            continue
        pos = [o for o, _ in rows]
        peak = max(bisect.bisect_left(pos, o + 4096) - i for i, o in enumerate(pos))
        jumps = sum(1 for _, st in rows if bin(st).count("1") >= 2)
        chaos = 0.0
        for o, st in rows:
            if st == full and shock_mode == "panel":
                o -= o & 15                                    # (a coded jump sits a few units off its beat)
            for div in (1024, 512, 341.333, 256, 170.667, 128, 85.333, 64):
                if abs(o / div - round(o / div)) < 1e-3:
                    chaos += CHAOS_WEIGHT.get(int(div), 0) if div < 1024 else 0
                    break
            else:
                chaos += 373.6
        chaos += 8.2 * len(offs)                               # (the fit also counts tempo changes)
        frozen, cur = 0, None                                  # beats with at least one freeze held
        for a, b in sorted(held):
            if cur and a <= cur[1]:
                cur[1] = max(cur[1], b)
            else:
                frozen += cur[1] - cur[0] if cur else 0
                cur = [a, b]
        frozen += cur[1] - cur[0] if cur else 0
        vals = [peak * bpm / 4, len(rows) * 60 / length, jumps * 60 / length,
                chaos * 60 / length, frozen / (end - start) * 10000]
        out[k] = [max(0, min(65535, int(v + 1e-6))) for v in vals]
    return out


# ---------------------------------------------------------------- background videos
# The game has 19 background videos (MOVIE/xxxx_mv.m2v in DATA/MDB_X1.DAT). A song record names
# its video by number at +20 (1-19, 0 = none) and has bit 0x2 set in the flags at +48 (read
# from the 77 stock records). The play screen opens the video by that number (0x18C380:
# archive 3, file number = record +20) through the game's file table, which is in memory.
# So more than 19 songs can have a video: songs share the 19 numbers, and just before the
# game opens a song's video the runtime (rt/wheels.c, 'read movie' in overrides.txt) points
# that number's file-table entry at the song's own video (the "videos" list in the wheel).
# Stock video format, read from the stock files' headers (MOVIE/thli_mv.m2v, sare_mv.m2v):
#   MPEG-2 video only, Main profile @ Main level, 448x336, 4:3, 30 frames/s, progressive,
#   4,000,000 bit/s constant, buffer 112 x 16384 bits, 4:2:0, I/P/B pictures with 2 B between,
#   about 15 pictures per group with a sequence header before each group, 8-bit DC,
#   non-linear quantiser, intra VLC table 1, a sequence end code, then zeros to a full sector.
# The settings below ask ffmpeg for the same things.
VIDEO_EXT = (".avi", ".mpg", ".mpeg", ".mp4", ".m2v", ".m4v", ".mkv", ".wmv", ".mov", ".flv", ".webm", ".ogv", ".divx")
VIDEO_W, VIDEO_H, VIDEO_FPS, VIDEO_BITRATE, VIDEO_BUFFER = 448, 336, 30, 4000000, 112 * 16384
MOVIE_NUMBERS = 19                  # the game's video files / numbers
VIDEO_START_TABLE = 0x380580        # see build_wheel


def find_video(simfile: Path, song):
    """(video file, beat it starts on) for a simfile, or None.

    #BGCHANGES entries are 'beat=file=...'; the first one that names a video file in the song
    folder is used. Without one, a video file lying in the song folder is used from beat 0."""
    folder = simfile.parent
    files = {p.name.lower(): p for p in folder.iterdir() if p.is_file() and p.suffix.lower() in VIDEO_EXT}
    if not files:
        return None
    for tag, value in sm2ddr.parse_msd(sm2ddr.read_text(simfile)):
        if not tag.startswith("BGCHANGES"):
            continue
        for item in value.split(","):
            parts = item.strip().split("=")
            if len(parts) < 2:
                continue
            hit = files.get(Path(parts[1].strip().replace("\\", "/")).name.lower())
            if hit:
                return hit, sm2ddr.num(parts[0], 0.0)
    return max(files.values(), key=lambda p: p.stat().st_size), 0.0


def encode_video(src: Path, start: float, duration: float, log=None) -> bytes:
    """Convert a video to the game's format. start: seconds into the music at which the
    video begins (negative: the video is already running when the music starts). The result
    lasts as long as the music; a shorter video repeats, as it does in StepMania."""
    exe = sn2.need_ffmpeg()
    # first a quick look: does a frame decode, and how long is it? (ffmpeg's "-stream_loop -1"
    # below never ends on a video with no frame it can decode, and starting past the end
    # gives no frames either - so those are found here and the start is wrapped into range)
    try:
        look = subprocess.run([exe, "-v", "info", "-i", str(src), "-map", "0:v:0", "-frames:v", "1", "-f", "null", "-"],
                              capture_output=True, stdin=subprocess.DEVNULL, timeout=120)
    except subprocess.TimeoutExpired:
        raise dc.DDRXError(f"video {src.name}: ffmpeg could not read it (gave up after 2 minutes)")
    info = look.stderr.decode("utf-8", "replace")
    if look.returncode or not re.search(r"frame=\s*1\b", info):
        raise dc.DDRXError(f"video {src.name}: no picture ffmpeg can decode")
    m = re.search(r"Duration: (\d+):(\d\d):(\d\d(?:\.\d+)?)", info)
    length = int(m[1]) * 3600 + int(m[2]) * 60 + float(m[3]) if m else 0.0
    if start < 0 and length > 0.5:
        start = -((-start) % length)                       # already running for longer than it lasts: where it is in its loop
    vf = [f"scale={VIDEO_W}:{VIDEO_H}:force_original_aspect_ratio=increase", f"crop={VIDEO_W}:{VIDEO_H}",
          "setsar=1", f"fps={VIDEO_FPS}"]
    # how many extra times to play it: a set number, never "-1" (forever), so a video ffmpeg
    # can't jump back to the start of (some AVIs) can't keep it busy for ever
    loops = math.ceil((duration + max(-start, 0)) / length) if length > 0.5 else 50
    args = [exe, "-v", "error", "-nostdin", "-progress", "pipe:1", "-stream_loop", str(loops)]
    if start < -0.02:                                     # cut off the part already played (a filter: "-ss" with looping loses frames)
        vf.insert(0, f"trim=start={-start:.3f},setpts=PTS-STARTPTS")
    elif start > 0.02:
        vf.append(f"tpad=start_duration={start:.3f}:color=black")
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "v.m2v"
        args += ["-i", str(src), "-an", "-vf", ",".join(vf), "-t", f"{duration:.3f}",
                 "-c:v", "mpeg2video", "-pix_fmt", "yuv420p", "-aspect", "4:3", "-r", str(VIDEO_FPS),
                 "-b:v", str(VIDEO_BITRATE), "-minrate", str(VIDEO_BITRATE), "-maxrate", str(VIDEO_BITRATE),
                 "-bufsize", str(VIDEO_BUFFER), "-g", "15", "-bf", "2", "-dc", "8",
                 "-non_linear_quant", "1", "-qmax", "28",       # ffmpeg only does the non-linear quantiser up to 28
                 "-intra_vlc", "1", "-seq_disp_ext", "1",
                 "-profile:v", "4", "-level:v", "8", "-f", "mpeg2video", str(out)]
        # ffmpeg reports how far it got ("-progress"): shown every 25%, and it is stopped if it
        # takes far longer than it should (normally well under the song's length)
        limit = 300 + 4 * duration
        err = Path(tmp) / "err.txt"
        with open(err, "wb") as ef:
            proc = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=ef, stdin=subprocess.DEVNULL)
            killed = []
            timer = threading.Timer(limit, lambda: (killed.append(1), proc.kill()))
            timer.start()
            shown = 0
            try:
                for line in proc.stdout:
                    if line.startswith(b"out_time_us=") and log and duration > 0:
                        try:
                            done = int(line[12:]) / 1e6 / duration
                        except ValueError:
                            continue
                        while shown < 3 and done >= (shown + 1) * 0.25:
                            shown += 1
                            log(f"        video {shown * 25}% done")
                code = proc.wait()
            finally:
                timer.cancel()
        if killed:
            raise dc.DDRXError(f"video {src.name}: ffmpeg was still busy after {limit / 60:.0f} minutes - gave up")
        if code or not out.is_file() or out.stat().st_size < 4096:
            raise dc.DDRXError(f"video {src.name}: ffmpeg failed: {err.read_bytes()[-300:]!r}")
        data = out.read_bytes()
    if not data.rstrip(b"\0").endswith(b"\x00\x00\x01\xb7"):
        data += b"\x00\x00\x01\xb7"                            # sequence end code, as the stock files have
    return sn2.pad(data)


def find_songs(source: Path, keeps: list, roots=None) -> list[Path]:
    """Song folders (each with one simfile) inside a pack zip or folder, in name order.
    roots: if a list, the folder the songs were found in (a zip's: where it was unpacked) is added to it."""
    if source.is_file() and source.suffix.lower() == ".zip":
        tmp = tempfile.TemporaryDirectory()
        keeps.append(tmp)
        with zipfile.ZipFile(source) as z:
            z.extractall(tmp.name)
        source = Path(tmp.name)
    if roots is not None:
        roots.append(source)
    folders = {}
    for p in sorted(source.rglob("*")):
        if p.suffix.lower() in (".sm", ".ssc") and p.is_file():
            cur = folders.get(p.parent)
            if cur is None or (cur.suffix.lower() == ".ssc" and p.suffix.lower() == ".sm"):
                folders[p.parent] = p                  # .sm preferred, as the converter does
    return [folders[k] for k in sorted(folders, key=lambda q: q.name.lower())]


def ram_patches(old: bytes, new: bytes):
    """[(address, new bytes, stock bytes)] where the program's data changed."""
    assert len(old) == len(new)
    out, i, n = [], 0, len(old)
    import numpy as np
    diff = np.nonzero(np.frombuffer(old, np.uint8) != np.frombuffer(bytes(new), np.uint8))[0]
    if not len(diff):
        return out
    start = prev = int(diff[0])
    for d in map(int, diff[1:]):
        if d - prev > 16:
            out.append((start, prev + 1))
            start = d
        prev = d
    out.append((start, prev + 1))
    res = []
    for a, b in out:
        if a < ELF_FILE_OFF:
            raise dc.DDRXError("The converter changed the program header - not expected")
        res.append((ELF_ADDR + a - ELF_FILE_OFF, bytes(new[a:b]), bytes(old[a:b])))
    return res


def place_exact(game, disc, placer, name, data):
    """Like sn2.Placer.put, but a file that fits its old space keeps its own (shorter) length,
    so a short video doesn't drag the rest of a 50 MB stock video into the wheel file."""
    x = game.entry(name)
    if len(data) > x["size"]:
        placer.put(name, data, lambda *a: None)
        return
    lba = game.dat_lba(x) + x["sector"]
    disc.seek(lba * SECTOR)
    disc.write(data)
    game.set_entry(name, x["sector"], data)


def build_wheel(iso: Path, simfiles: list[Path], out_file: Path, name: str, shock_mode=SHOCK_DEFAULT, log=print, commit=True,
                places=None, keys=None):
    """One wheel from up to 75 simfiles. Returns the list of (slot, title) placed.
    commit=False: the finished wheel is left in out_file + ".tmp" (build_pack puts all of a
    pack's parts in place together, once every part is built).
    places: the song-table slot (record index) for each simfile (build_pack keeps a song's
    slot across rebuilds); None = the free slots in order. keys: each simfile's song key
    (song_key); None = from its folder name."""
    game = dc.DDRXGame(iso)
    stock_elf = bytes(game.elf)
    sn2.need_ffmpeg()
    slots = [c for c, r in sorted(game.slot_map.items(), key=lambda x: x[1]["index"]) if r["index"] not in SKIP_SLOTS]
    if len(simfiles) > len(slots):
        raise dc.DDRXError(f"{len(simfiles)} songs do not fit one wheel ({len(slots)})")
    if places is not None:                       # the slots asked for, as slot codes (in the same order as simfiles)
        by_index = {r["index"]: c for c, r in game.slot_map.items()}
        if len(set(places)) != len(places) or any(i not in by_index or i in SKIP_SLOTS for i in places):
            raise dc.DDRXError("bad slot list")
        slots = [by_index[i] for i in places]
    if keys is None:
        keys = [song_key(s.parent.name) for s in simfiles]
    chartpack = game.read(dc.CSQ)
    chart_items = dc.split_pack(chartpack)
    artpack = game.read(dc.ART)
    art_items = dc.split_pack(artpack)
    changed_chart, changed_art, audio, placed, warnings = set(), set(), [], [], []
    videos = []                                  # (slot code, file with its converted video) for songs that bring one
    vtmp = tempfile.TemporaryDirectory()         # converted videos wait on disk, not in memory (one is 30-50 MB)
    for number, (code, simfile, skey) in enumerate(zip(slots, simfiles, keys), 1):
        index = game.slot_map[code]["index"]
        try:
            song = sm2ddr.parse_simfile(simfile)
            messages = []
            layout = {}                                          # which chart landed in each slot (ratings follow it)
            chart, _, shift = sn2.ps2_chart(song, messages, shock_mode=shock_mode, ddrx=True, layout=layout)
            has_shock = chart_has_shock(chart, shock_mode)
            enc = sn2.lz_compress(chart)
            if sn2.lz_decompress(enc) != chart:
                raise dc.DDRXError("chart failed the compression round trip")
            audiofile = sm2ddr.find_file(simfile.parent, song.music, ["*.ogg", "*.mp3", "*.wav", "*.flac"])
            if not audiofile:
                raise dc.DDRXError("no music file")
            full_name, sel_name = f"MUSIC/{code}.vig", f"SEL/{code}_s.vig"
            pcm = sm2ddr.decode_audio(audiofile, shift)
            full = sn2.pad(sn2.vig_encode(pcm, game.read(full_name)[:sn2.SECTOR]))
            seconds = len(pcm) / 44100
            del pcm
            start = song.sample_start if song.sample_start >= 0 else 30.0
            preview = sm2ddr.decode_audio(audiofile, 0, start, 15.0, fade=True)
            sel = sn2.pad(sn2.vig_encode(preview[:15 * 44100], game.read(sel_name)[:sn2.SECTOR]))
            del preview
            art = dc.build_art_entry(art_items[index], song, simfile, warnings, slot=code, replace_banner=True)
            video = None
            try:                                                 # a bad video must not lose the song
                found = find_video(simfile, song)
                if found:
                    # the music was delayed by `shift` seconds when shift > 0, so the video is too
                    log(f"  [{number}/{len(simfiles)}] converting the video {found[0].name} ({found[0].stat().st_size / 1e6:.0f} MB) - this can take a few minutes")
                    video = encode_video(found[0], sm2ddr.seconds_at(song, found[1]) + max(shift, 0), seconds, log)
            except Exception as e:
                messages.append(f"video left out: {e}")
        except Exception as e:                                   # one bad song must not lose the pack
            log(f"  [{number}/{len(simfiles)}] SKIPPED {simfile.parent.name}: {e}")
            continue
        if video:
            vfile = Path(vtmp.name) / f"{code}.m2v"
            vfile.write_bytes(video)
            videos.append((code, vfile))
            vsize = len(video)
            video = True
        for m in messages:
            log(f"  note: {simfile.parent.name}: {m}")
        chart_items[index] = enc
        changed_chart.add(index)
        if art != art_items[index]:
            art_items[index] = art
            changed_art.add(index)
        dc.patch_bpm(game.elf, game.slot_map[code]["record_offset"], song)
        dc.patch_ratings(game.elf, game.slot_map[code]["record_offset"], song, layout)
        rec = game.slot_map[code]["record_offset"]
        # the groove radar for the new charts (see "groove radar"); charts it doesn't have: 0
        radar = groove_radar(chart, shock_mode)
        for k in range(9):
            for v in range(5):
                struct.pack_into("<H", game.elf, rec + 52 + v * 18 + k * 2, radar.get(k, [0] * 5)[v])
        # the "has shock arrows" flag, set or cleared to match the new charts (see SHOCK_FLAG)
        flags = struct.unpack_from("<I", game.elf, rec + 48)[0]
        struct.pack_into("<I", game.elf, rec + 48, (flags | SHOCK_FLAG) if has_shock else (flags & ~SHOCK_FLAG))
        # No background video unless the song brings one (those are set up further down):
        # 19 stock songs have their own video, and a song put in one of those slots played
        # that video. In the song record, the word at +20 is the video number (1-19, 0 =
        # none) and bit 0x2 of the flags at +48 is set only for video songs (read from the 77
        # stock records). Tested on Linux with slot "thli": with both cleared the game reads
        # no video data and the song plays on the normal stage.
        if not video:
            struct.pack_into("<I", game.elf, rec + 20, 0)
            struct.pack_into("<I", game.elf, rec + 48, struct.unpack_from("<I", game.elf, rec + 48)[0] & ~2)
        audio += [(full_name, full), (sel_name, sel)]
        title = (song.title or simfile.parent.name)
        # Find a song (version 3): a second name to search by - the transliteration, else the
        # folder name for a title that isn't plain ASCII (a Japanese title can't be typed in the menu)
        try: shown, _ = dc.display_metadata(simfile, song)
        except Exception: shown = title
        search = shown if shown and shown != title else ("" if title.isascii() else simfile.parent.name)
        placed.append((index, title, search, skey))
        log(f"  [{number}/{len(simfiles)}] slot {code}: {title}" + (f" (with video, {vsize / 1e6:.0f} MB)" if video else ""))
    if not placed:
        raise dc.DDRXError("No song in this pack could be converted")
    patches = [(dc.CSQ, sn2.pad(dc.repack(chartpack, chart_items, changed_chart, align=1, images=False)))]
    if changed_art:
        patches.append((dc.ART, sn2.pad(dc.repack(artpack, art_items, changed_art, align=4, images=True))))
    disc = SparseDisc(iso)
    placer = sn2.Placer(game, disc)
    for fname, content in audio + patches:
        placer.put(fname, content, lambda *a: None)
    # Videos: each song's video is given one of the game's 19 video numbers - its slot's own
    # if the slot had a video, otherwise a free one, and once all 19 are given out they are
    # shared. The first song with a number can use that video file's own space on the disc
    # (when it fits); every other video goes past the end of the disc, and is copied into
    # the wheel file straight from its temporary file. The song record is pointed at the
    # number, and the "videos" list says where each song's video is (see "background videos").
    movie_names = [k for k in game.toc if k.startswith("MOVIE/")]             # in number order: 1 = first
    stock_number = {c: struct.unpack_from("<I", stock_elf, game.slot_map[c]["record_offset"] + 20)[0] for c, _ in videos}
    taken = {n for n in stock_number.values() if 1 <= n <= len(movie_names)}
    free = [n for n in range(1, len(movie_names) + 1) if n not in taken]
    used, shared, vlist, extra_runs = set(), 0, [], []
    for k, (code, vfile) in enumerate(videos):
        n = stock_number[code]
        if n not in taken or n in used:
            n = free.pop(0) if free else 1 + shared % len(movie_names)
            if n in used:
                shared += 1
        rec = game.slot_map[code]["record_offset"]
        mname = movie_names[n - 1]
        x = game.entry(mname)
        entry_addr = ELF_ADDR + x["pos"] - ELF_FILE_OFF
        if n not in used:                                   # first song with this number: in the file's own place if it fits
            place_exact(game, disc, placer, mname, vfile.read_bytes())
            vlist.append((ELF_ADDR + rec - ELF_FILE_OFF, entry_addr, x["sector"], x["size"], x["crc"]))
        else:                                               # past the end of the disc: given its sectors below
            extra_runs.append((len(vlist), vfile, game.dat_lba(x)))
            vlist.append([ELF_ADDR + rec - ELF_FILE_OFF, entry_addr, 0, 0, 0])
        used.add(n)
        # The video only starts for songs listed in the game's video start table (0x380580:
        # 19 entries of 16 bytes, song id then start time, all times 0). The play screen looks
        # the song's id (record +32) up there (function 0x196F50) and starts the video when
        # the song clock reaches that time (0x2EDE3C). A song in a slot that never had a video
        # is not in the list - its video was loaded but never started - so the list is
        # rewritten with this wheel's first 19 video songs; for the rest the runtime makes
        # the lookup find them ('branch vidstart' in overrides.txt).
        if k < 19:
            entry = VIDEO_START_TABLE - ELF_ADDR + ELF_FILE_OFF + 16 * k
            struct.pack_into("<4I", game.elf, entry, struct.unpack_from("<H", game.elf, rec + 32)[0], 0, 0, 0)
        struct.pack_into("<I", game.elf, rec + 20, n)
        struct.pack_into("<I", game.elf, rec + 48, struct.unpack_from("<I", game.elf, rec + 48)[0] | 2)
    videos.clear()
    placer.finish()
    # the shared videos' sectors: after everything else past the end of the disc. They never
    # go into the SparseDisc (that would hold them all in memory); the wheel file gets them
    # straight from their temporary files.
    free = placer.free
    if free < game.total and free + 1 > game.total - 260:
        free = game.total
    files_runs = []
    for i, vfile, dat in extra_runs:
        data = vfile.read_bytes()
        count = math.ceil(len(data) / SECTOR)
        if free < game.total and free + count > game.total - 260:
            free = game.total                               # stay clear of the end of the disc (as sn2.Placer does)
        crc = int(np.frombuffer(data, np.uint8).sum(dtype=np.uint64)) & 0xFFFFFFFF   # the file table's checksum (as sn2 set_entry)
        vlist[i][2:] = [free - dat, len(data), crc]
        files_runs.append((free, vfile, count))
        free += count
    data = None                                         # (the last video, no longer needed)
    runs = [(n, d) for n, d in disc.changed_runs() if n != 16]   # sector 16: the disc's size field, not needed
    rams = ram_patches(stock_elf, game.elf)
    blobs = []
    for nm in (dc.CSQ, dc.ART):
        e = game.entry(nm)
        blobs.append((game.dat_lba(e) + e["sector"], e["size"]))
    # ---- write
    head = 8 + 4 * 5 + 64 + 4
    allruns = sorted([(n, d, len(d) // SECTOR) for n, d in runs] + list(files_runs), key=lambda r: r[0])   # (sector, bytes or a file, sectors)
    table = len(placed) * 64 + len(allruns) * 16 + len(rams) * 24 + len(blobs) * 8 + len(vlist) * 20 + len(placed) * (192 + 4)
    off = head + table
    out_file.parent.mkdir(parents=True, exist_ok=True)
    tmp = out_file.with_suffix(".tmp")
    with tmp.open("wb") as f:
        f.write(MAGIC + struct.pack("<5I", 4, len(placed), len(allruns), len(rams), len(blobs)))
        f.write(name.encode("ascii", "replace")[:63].ljust(64, b"\0"))
        f.write(struct.pack("<I", len(vlist)))
        for slot, title, _, _ in placed:
            f.write(struct.pack("<H", slot) + title.encode("ascii", "replace")[:61].ljust(62, b"\0"))
        for n, d, count in allruns:
            f.write(struct.pack("<IIQ", n, count, off))
            off += count * SECTOR
        for addr, new, old in rams:
            f.write(struct.pack("<IIQQ", addr, len(new), off, off + len(new)))
            off += 2 * len(new)
        for lsn, size in blobs:
            f.write(struct.pack("<II", lsn, size))
        for v in vlist:
            f.write(struct.pack("<5I", *v))
        for _, title, search, _ in placed:                  # version 3: the names in UTF-8
            f.write(utf8_field(title, 96) + utf8_field(search, 96))
        for *_, skey in placed:                            # version 4: the song keys
            f.write(struct.pack("<I", skey))
        for n, d, count in allruns:
            if isinstance(d, Path):
                data = d.read_bytes()
                f.write(data + b"\0" * (count * SECTOR - len(data)))
            else:
                f.write(d)
        for addr, new, old in rams:
            f.write(new)
            f.write(old)
    if commit:
        tmp.replace(out_file)
    vtmp.cleanup()
    log(f"  wrote {out_file.name}: {len(placed)} songs, {sum(c for _, _, c in allruns) * SECTOR / 1e6:.0f} MB"
        + (f", {len(vlist)} videos" if vlist else ""))
    return [(slot, title) for slot, title, _, _ in placed]


# a pack name as a safe file name
def safe_name(s: str) -> str:
    s = "".join(ch if ch.isalnum() or ch in " -_()" else "_" for ch in s).strip()
    return s[:48] or "pack"


# ---- wheel file names. Each pack's wheels get names no other pack's wheels have, and keep
# them when the pack is converted again (its scores, and every profile's, are kept under the
# wheel's name: wheels/NAME.scores, profiles/<profile>/NAME.scores). Before: the name was
# source.stem, so folders "ITG.1" and "ITG.2" both made "ITG.ddrxwheel" (the second replaced
# the first, and both got a .done note); names cut to 48 characters could also meet.
# wheels/wheel_sources.txt keeps which pack each wheel file was made from ("file<TAB>pack").
SOURCES = "wheel_sources.txt"


def pack_key(source: Path) -> str:
    """What a pack is known by in wheel_sources.txt: its own file or folder name."""
    return source.name


def read_sources(wheels_dir: Path) -> dict:
    """wheel_sources.txt as {wheel file name: pack}."""
    try:
        lines = (wheels_dir / SOURCES).read_text("utf-8").splitlines()
    except OSError:
        return {}
    return dict(ln.split("\t", 1) for ln in lines if "\t" in ln)


def write_sources(wheels_dir: Path, owners: dict):
    """wheel_sources.txt written whole, then put in place."""
    tmp = wheels_dir / (SOURCES + ".tmp")
    tmp.write_text("# which song pack each wheel file was made from (ddrx_wheels.py keeps this)\n"
                   + "".join(f"{w}\t{s}\n" for w, s in sorted(owners.items())), "utf-8")
    tmp.replace(wheels_dir / SOURCES)


def wheel_names(source: Path, wheels_dir: Path, parts: int, name=None, previous=()) -> list:
    """The names for a pack's wheel files (without .ddrxwheel).
    1. The wheels this pack made before, when there are as many: wheel_sources.txt says so, or
       its .done note (`previous`) lists them and no other pack has claimed them.
    2. Otherwise the pack's name - a zip's without ".zip", a folder's whole name ("ITG.1" ->
       "ITG_1", no longer "ITG") - with " - 2", " - 3", ... when another pack has it. A wheel file
       no pack has claimed yet (made before wheel_sources.txt) with exactly that name is taken
       to be this pack's, as before."""
    owners = read_sources(wheels_dir)
    me = pack_key(source)
    mine = sorted(w for w, s in owners.items() if s == me)
    prev = [p for p in previous if p.endswith(".ddrxwheel") and owners.get(p, me) == me]
    for old in (mine, prev):
        if len(old) == parts:
            return [w[:-len(".ddrxwheel")] for w in sorted(old)]
    base = safe_name(name or (source.stem if source.suffix.lower() == ".zip" else source.name))

    def free(nm, first):
        f = f"{nm}.ddrxwheel"
        if f in owners:
            return owners[f] == me
        return not (wheels_dir / f).exists() or first   # (an unclaimed file with the plain name: this pack's, as before)
    for n in range(1, 1000):
        b = base if n == 1 else f"{base[:44]} - {n}"
        names = [b if parts == 1 else f"{b} ({k + 1})" for k in range(parts)]
        if all(free(x, n == 1) for x in names):
            return names
    raise dc.DDRXError("no free wheel name")


def place_songs(source: Path, wheels_dir: Path, songs: list, keys: list, name, previous, log):
    """Which wheel part and song-table slot each song gets: (part names, [{slot: song number}]).
    Scores are kept by wheel name and slot, so a song that was in the pack before stays where
    it was: known by its key (wheel files version 4), or by its title in older wheel files.
    New songs take the free slots, part by part, then new parts. The pack's existing part
    names are kept (one part "X" stays "X"; more become "X (2)", ...). Before, songs were
    simply put in name order, so adding "Alpha" moved "Bravo" into another slot - and onto
    another song's scores (found by a code review)."""
    free_slots = [i for i in range(77) if i not in SKIP_SLOTS]
    owners = read_sources(wheels_dir)
    me = pack_key(source)
    old = sorted({w for w, s in owners.items() if s == me} |
                 {p for p in previous if p.endswith(".ddrxwheel") and owners.get(p, me) == me and (wheels_dir / p).exists()},
                 key=lambda w: [int(t) if t.isdigit() else t for t in re.split(r"(\d+)", w)])
    old = [w for w in old if (wheels_dir / w).exists()]
    plan = [dict() for _ in old]
    used = [set() for _ in old]                           # slots that had a song before: a new song takes one only when no other is free
    if old:
        titles = {}
        def title_of(i):                                  # the title build_wheel stores, for matching older wheel files
            if i not in titles:
                try: t = sm2ddr.parse_simfile(songs[i]).title or songs[i].parent.name
                except Exception: t = songs[i].parent.name
                titles[i] = t
            return titles[i]
        left = set(range(len(songs)))
        for k, w in enumerate(old):
            for slot, atitle, utitle, key in read_wheel_songs(wheels_dir / w):
                used[k].add(slot)
                if slot in SKIP_SLOTS or slot >= 77 or slot in plan[k]:
                    continue
                if key is not None:
                    hit = next((i for i in sorted(left) if keys[i] == key), None)
                else:
                    hit = next((i for i in sorted(left) if (utitle is not None and title_of(i) == utitle)
                                or title_of(i).encode("ascii", "replace")[:61].decode("ascii") == atitle), None)
                if hit is not None:
                    plan[k][slot] = hit; left.discard(hit)
        new = sorted(left)
        kept = len(songs) - len(new)
        if kept:
            log(f"  {kept} songs keep their slots (and scores); {len(new)} new")
    else:
        new = list(range(len(songs)))
    # New songs: the first free slot of the first part with room - one that never had a song
    # first: a slot freed by a removed song may still hold its scores in a scores file of the
    # old kind (no song keys), and the game could only tell them apart from version 4 on.
    for i in new:
        for k in range(len(plan) + 1):
            if k == len(plan):
                plan.append({}); used.append(set())
            free = [s for s in free_slots if s not in plan[k]]
            if free:
                fresh = [s for s in free if s not in used[k]]
                plan[k][(fresh or free)[0]] = i
                break
    while plan and not plan[-1]:                          # (parts left empty at the end: gone)
        plan.pop()
    keep = [k for k, p in enumerate(plan) if p]           # (an empty part in the middle: gone too)
    if not old:
        names = wheel_names(source, wheels_dir, len(plan), name, previous)
    else:
        names = [w[:-len(".ddrxwheel")] for w in old[:len(plan)]]
        stem = re.sub(r" \(\d+\)$", "", names[0])
        taken = set(owners) | {p.name for p in wheels_dir.glob("*.ddrxwheel")}
        n = 2
        while len(names) < len(plan):                     # more parts than before: "X (2)", "X (3)", ... not yet used
            cand = f"{stem} ({n})"; n += 1
            if f"{cand}.ddrxwheel" not in taken or owners.get(f"{cand}.ddrxwheel") == me:
                if cand not in names:
                    names.append(cand)
    return [names[k] for k in keep], [plan[k] for k in keep]


def build_pack(iso: Path, source: Path, wheels_dir: Path, name=None, shock_mode=SHOCK_DEFAULT, log=print, previous=()):
    """A pack (zip or folder) -> one wheel file, or several when it has more than 75 songs.
    previous: wheel file names this pack's .done note lists (made by an earlier conversion)."""
    keeps = []
    try:
        roots = []
        songs = find_songs(source, keeps, roots)
        if not songs:
            raise dc.DDRXError(f"No .sm or .ssc files in {source.name}")
        wheels_dir.mkdir(parents=True, exist_ok=True)
        keys = [song_key(s.parent.relative_to(roots[0]).as_posix()) for s in songs]
        names, plan = place_songs(source, wheels_dir, songs, keys, name, previous, log)
        parts = len(names)
        base = names[0]
        log(f"{base}: {len(songs)} songs -> {parts} wheel{'s' if parts > 1 else ''}")
        # Every part is built first (into NAME.tmp) and only then are they all put in place:
        # before, each part replaced its old wheel as soon as it was built, so a later part
        # failing left the new part 1 with the old part 2 (songs moved between parts could be
        # there twice or not at all). A part this pack had before and no longer has is set
        # aside as NAME.ddrxwheel.old (the game only reads .ddrxwheel files), not deleted.
        made, tmps = [], []
        try:
            for k, nm in enumerate(names):
                out = wheels_dir / f"{nm}.ddrxwheel"
                part = sorted(plan[k].items())           # (slot, song number), by slot
                build_wheel(iso, [songs[i] for _, i in part], out, nm, shock_mode, log, commit=False,
                            places=[s for s, _ in part], keys=[keys[i] for _, i in part])
                tmps.append(out.with_suffix(".tmp"))
                made.append(out)
        except BaseException:
            for t in tmps:
                t.unlink(missing_ok=True)
            raise
        owners = read_sources(wheels_dir)
        for t, out in zip(tmps, made):
            t.replace(out)
            owners[out.name] = pack_key(source)
        for w_, s_ in list(owners.items()):              # parts of this pack that are no more
            if s_ == pack_key(source) and w_ not in {m.name for m in made}:
                old = wheels_dir / w_
                if old.exists():
                    old.replace(wheels_dir / (w_ + ".old"))
                    log(f"  {w_} is no longer one of this pack's wheels: set aside as {w_}.old")
                del owners[w_]
        write_sources(wheels_dir, owners)
        return made
    finally:
        for k in keeps:
            k.cleanup()


# Converter revision, kept in each pack's .done note. Raise it when wheels need rebuilding.
#   2: imported songs no longer play the replaced song's background video
#   3: a simfile's own video is converted and played
#   4: full rows of mines become shock arrows
#   5: every mine becomes a shock arrow on its own panel; jumps on every panel are coded
#   6: every song can have its video (no longer 19 per wheel); videos that wouldn't convert no longer stall
#      (also in 6: groove radar from the charts; titles in Japanese and other scripts drawn with a font that has them)
#   7: charts with their own timing (split timing) keep it; a pack's missing Beginner/Challenge is no
#      longer filled with a copy that shows the wrong rating, and ratings come from the converted charts;
#      Double-only packs no longer put second-pad notes into Single charts
#   8: wheel files version 3 - each song's real title in UTF-8 and a name to search by, so Find
#      a song finds Japanese titles (by their transliteration or folder name)
#   9: charts with their own timing: one-panel shock arrows keep their panel (the panel code is
#      written after the notes are moved) and a freeze end that meets a step on another panel
#      is kept (only the panel with the step loses its freeze end)
#  10: songs keep their slots when a pack is rebuilt (place_songs) and wheel files version 4 carry
#      song keys, so scores stay with their songs; a pack that grows keeps its first part's name
REV_LINE = "converter 10\n"


def scan(iso: Path, songs_dir: Path, wheels_dir: Path, log=print):
    """Convert every pack in songs_dir that has no wheel yet (a .done note marks finished packs)."""
    songs_dir.mkdir(parents=True, exist_ok=True)
    wheels_dir.mkdir(parents=True, exist_ok=True)
    n = 0
    for p in sorted(songs_dir.iterdir()):
        if p.name.startswith(".") or p.suffix.lower() in (".done", ".failed", ".part", ".crdownload"):
            continue
        if not (p.is_dir() or p.suffix.lower() == ".zip"):
            continue
        mark = songs_dir / (p.name + ".done")
        failed = songs_dir / (p.name + ".failed")
        if failed.exists() and failed.read_text(errors="replace").startswith(REV_LINE):
            continue                                                       # delete the .failed note to try again (a newer converter tries again by itself)
        if mark.exists() and mark.read_text(errors="replace").startswith(REV_LINE):
            continue                                                       # packs converted by an older converter are done again
        try:
            prev = mark.read_text(errors="replace").splitlines()[1:] if mark.exists() else []   # (wheels this pack made before: same names again)
            made = build_pack(iso, p, wheels_dir, log=log, previous=prev)
            mark.write_text(REV_LINE + "\n".join(m.name for m in made))
            n += 1
        except Exception as e:
            log(f"FAILED {p.name}: {e}")
            failed.write_text(REV_LINE + str(e))
        else:
            if failed.exists():
                failed.unlink()                                            # (our own note from an older converter)
    log(f"{n} new pack{'s' if n != 1 else ''} converted")
    return n


# command line: build one pack, or scan the songs folder for new ones
def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build")
    b.add_argument("iso"), b.add_argument("pack"), b.add_argument("wheels")
    b.add_argument("--name"), b.add_argument("--shock", default=SHOCK_DEFAULT, choices=("panel", "all", "any", "ignore"))
    s = sub.add_parser("scan")
    s.add_argument("iso"), s.add_argument("songs"), s.add_argument("wheels")
    a = ap.parse_args(argv)
    try:
        if a.cmd == "build":
            build_pack(Path(a.iso), Path(a.pack), Path(a.wheels), a.name, a.shock)
        else:
            scan(Path(a.iso), Path(a.songs), Path(a.wheels))
    except (dc.DDRXError, sn2.SN2Error) as e:
        print("ERROR:", e)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
