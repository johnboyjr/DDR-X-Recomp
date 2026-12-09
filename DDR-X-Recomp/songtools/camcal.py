#!/usr/bin/env python3
"""DDR X recomp - camera calibration: reads a slow-motion phone video of the game's camera
test (Tab menu -> Timing -> Camera test) or of its phone test in a song (Tab menu -> Timing ->
Phone test in a song) and works out this PC's delays from it.

    python camcal.py VIDEO [--out camera_calibration.txt] [--quiet]

The test has two parts, filmed in one go (see rt/plat_win32.c, "Camera test"):
  1. 10 beats: the screen flashes white and a 1 kHz click is played, the way a beat in the
     game would be shown and heard.          -> how far the SOUND is BEHIND the PICTURE
  2. you tap an arrow 10 times; each tap flashes the screen at once.
                                             -> how long from a TAP to the SCREEN answering
The phone test in a song (rt/rt.c "Phone test in a song") is found by its start pattern:
three flashes with clicks 0.3 s apart. After it come up to 16 marks on autoplay's steps, each
a flash and a click made together by the game itself (its picture and its sound), so the
video shows how far apart they reach you through everything you play with; there is no tap
part. Its answer is the median over the marks, with how much they agree.
What it does with the video (needs FFmpeg and NumPy, like the song tools):
  - every picture is shrunk and its brightness taken; a flash starts at the first picture
    that is clearly brighter than the dark ones around it (minus half a picture's time,
    since the screen lit up somewhere between that picture and the one before);
  - around each flash the sound is searched for the click (the strength of the 1 kHz tone):
    found = a beat of part 1; if not, for a sudden sound just before it = a tap of part 2;
  - the middle value (median) of each kind is taken.
Videos the phone has already slowed down (iPhones hand slow-motion over like that: 30
pictures a second, the middle played 2, 4 or 8 times slower with the sound slowed and
lowered too) are understood: how long each flash lasts in the video says how slowed-down
it is there, and times are scaled back.
It reports the two delays and writes them to camera_calibration.txt next to the game. It
does NOT suggest a timing offset: the two added up were tried as one on the player's PC
(+82 ms) and were far off - the next songs came out 89 and 64 ms early on average. What
they are good for: seeing whether sound and picture match (part 1 near 0 is what you
want), and comparing set-ups (another screen, speakers, pad). The timing offset itself is
found in the game: Tab -> Timing -> "Use the last song's median".
How exact: a 240-a-second video shows the screen every 4.2 ms, and the phone's own
sound / picture sync is taken on trust - expect answers good to about 5 ms. Hold the phone
within arm's length of the screen and the pad or keys (sound takes 3 ms per metre).
The video is only read.
"""
from __future__ import annotations

import argparse
import re
import subprocess
import sys
from pathlib import Path

import numpy as np

RATE = 48000                                           # the sound is read at this many samples a second
W, H = 64, 36                                          # pictures are shrunk to this before measuring


class CamError(Exception):
    """A problem to tell the player about."""


def read_video(path: Path):
    """Brightness of every picture (0..255) and the time each was taken, from ffmpeg."""
    cmd = ["ffmpeg", "-v", "info", "-nostdin", "-i", str(path), "-an", "-vf", f"scale={W}:{H},format=gray,showinfo",
           "-fps_mode", "passthrough", "-f", "rawvideo", "-"]
    try:
        p = subprocess.run(cmd, capture_output=True)
    except FileNotFoundError:
        raise CamError("FFmpeg was not found. Install it (it is also needed for song packs) and try again.")
    if p.returncode != 0 and b"fps_mode" in p.stderr:   # an older ffmpeg: the option had another name
        cmd[cmd.index("-fps_mode"):cmd.index("-fps_mode") + 2] = ["-vsync", "passthrough"]
        p = subprocess.run(cmd, capture_output=True)
    if p.returncode != 0 or len(p.stdout) < W * H * 10:
        raise CamError("FFmpeg could not read pictures from that file. Is it the video from the phone?")
    times = np.array([float(x) for x in re.findall(rb"pts_time:\s*([0-9.]+)", p.stderr)])
    frames = np.frombuffer(p.stdout, np.uint8)
    n = min(len(times), len(frames) // (W * H))
    bright = frames[:n * W * H].reshape(n, H * W).astype(np.float32).mean(axis=1)
    return bright, times[:n]


def read_sound(path: Path):
    """The video's sound as one channel of numbers between -1 and 1."""
    p = subprocess.run(["ffmpeg", "-v", "error", "-nostdin", "-i", str(path), "-vn", "-ac", "1", "-ar", str(RATE), "-f", "s16le", "-"],
                       capture_output=True)
    if p.returncode != 0 or len(p.stdout) < RATE:
        raise CamError("That video has no sound. Film with the ordinary slow-motion mode, sound on.")
    return np.frombuffer(p.stdout, np.int16).astype(np.float32) / 32768.0


def find_flashes(bright, times):
    """Every flash in the video as (when it started, how long it lasted) in the video's own seconds; the start has half a picture's time taken off."""
    lo, hi = np.percentile(bright, 20), np.percentile(bright, 99.7)
    if hi - lo < 25:
        raise CamError("No flashes were found in the video. Point the phone at the game window and film the whole test.")
    above = bright > lo + 0.5 * (hi - lo)
    step = float(np.median(np.diff(times)))
    change = np.diff(above.astype(np.int8))
    ons, offs = np.flatnonzero(change == 1) + 1, np.flatnonzero(change == -1) + 1
    out = []
    for i in ons:
        later = offs[offs > i]
        if len(later):
            out.append((float(times[i]) - step / 2, float(times[later[0]] - times[i])))
    return out, step


def slowdown(length):
    """How many times slower than life the video runs around a flash, from how long the flash lasts in it (a flash is 0.1 s in life).
    Phones hand over slow-motion videos already slowed down, 2, 4 or 8 times, often only in the middle, with the ends at normal
    speed - and the sound slowed and lowered with them. 0 = not one of those (a flash caught while the speed was changing)."""
    r = length / 0.1
    for f in (1, 2, 4, 8):
        if 0.8 * f <= r <= 1.4 * f:                   # (a flash is seen a little long: the screen fades, and pictures are whole steps)
            return f
    return 0


def tone_strength(snd, hz, window):
    """How strong the tone of that pitch is, sample by sample (averaged over `window` samples starting at each one)."""
    t = np.arange(len(snd)) / RATE
    return np.sqrt(smooth_ahead(snd * np.cos(2 * np.pi * hz * t), window) ** 2 + smooth_ahead(snd * np.sin(2 * np.pi * hz * t), window) ** 2)


def smooth_ahead(x, n):
    """Average of the n samples starting at each sample."""
    c = np.cumsum(np.insert(x, 0, 0.0))
    out = (c[n:] - c[:-n]) / n
    return np.concatenate([out, np.full(len(x) - len(out), out[-1] if len(out) else 0.0)])


def rise(env, a, z, share, floor_factor, floor):
    """In env[a:z]: where the loudest moment starts (the last place before the peak under `share` of it), or None when the peak is
    not at least floor_factor times the usual level `floor` (nothing was heard there)."""
    a, z = max(0, a), min(len(env), z)
    if z - a < 10:
        return None
    seg = env[a:z]
    i = int(np.argmax(seg))
    if seg[i] < floor_factor * floor:
        return None
    on = i
    while on > 0 and seg[on] > share * seg[i]:
        on -= 1
    return a + on


def measure(path: Path, log=print):
    """The whole measurement: returns what was found, in ms (sound_behind_picture, press_to_screen).
    Each flash is looked at on its own: how slowed-down the video is there (slowdown), then the sound around it - a click (the
    1 kHz tone, lowered by the same factor) near it makes it a beat of part 1; otherwise a sudden sound just before it makes it
    a tap of part 2. Times are divided by the slow-down to get back to life-size milliseconds. Of each kind, only flashes filmed
    at the best picture rate in the video count (a video slowed in the middle has its ends at 30 a second)."""
    bright, times = read_video(path)
    snd = read_sound(path)
    flashes, step = find_flashes(bright, times)
    tones, loud = {}, {}
    beats, taps, skipped = [], [], 0                   # (ms, pictures a second in life there)
    for start, length in flashes:
        f = slowdown(length)
        if not f:
            skipped += 1
            continue
        if f not in tones:
            tones[f] = tone_strength(snd, 1000.0 / f, 240 * f)       # 5 ms of life
            loud[f] = smooth_ahead(np.abs(snd), 240 * f)
        w = 240 * f
        i0 = int(start * RATE)
        floor = float(np.median(tones[f][max(0, i0 - 2 * RATE * f):i0 + 2 * RATE * f]))
        a, z = max(0, i0 - int(0.3 * f * RATE)), min(len(snd), i0 + int(0.3 * f * RATE))
        on = rise(tones[f], a, z, 0.35, 12, floor)
        if on is not None:                             # a click, or just a loud moment with a little of that pitch in it (a tap)?
            pk = a + int(np.argmax(tones[f][a:z]))     # a pure tone's strength is about 0.8 of the loudness there; a knock's far less
            if tones[f][pk] < 0.45 * loud[f][pk]:
                on = None
        if on is not None:
            beats.append((((on + w / 2) / RATE - start) / f * 1000, f / step, start / f))   # (+ when, in life seconds - roughly: for the start pattern)
            continue
        floor = float(np.median(loud[f][max(0, i0 - 2 * RATE * f):i0 + 2 * RATE * f]))
        on = rise(loud[f], i0 - int(0.35 * f * RATE), i0 - int(0.005 * f * RATE), 0.5, 3.0, floor)   # (3 times the usual level: taps are quiet next to the clicks)
        if on is not None:
            taps.append(((start - (on + w / 2) / RATE) / f * 1000, f / step))
    sp = start_pattern(beats)
    if sp is not None:                                 # the phone test in a song: the marks after the start pattern; no tap part
        marks = [(v, r) for v, r, t in beats[sp + 3:]]
        log(f"Video: {len(bright)} pictures, {1 / step:.0f} a second; the phone test in a song (start pattern found), {len(marks)} marks after it"
            + (f"; {skipped} flashes while the speed was changing (left out)" if skipped else ""))
        return in_song(marks, log)
    beats = [(v, r) for v, r, t in beats]
    log(f"Video: {len(bright)} pictures, {1 / step:.0f} a second; {len(flashes)} flashes: {len(beats)} with a click, {len(taps)} with a tap before them"
        + (f", {skipped} while the speed was changing (left out)" if skipped else ""))
    res = {}
    for name, got, what in (("sound_behind_picture", beats, "Part 1"), ("press_to_screen", taps, "Part 2")):
        if not got:
            log(f"  {what}: nothing found.")
            continue
        best = max(r for _, r in got)
        use = [v for v, r in got if r >= best * 0.6]   # only the ones filmed at the best rate
        if best < 100:
            log(f"  note: {what.lower()} was filmed at {best:.0f} pictures a second - only good to about {500 / best:.0f} ms. Use slow motion.")
        if len(use) < 4:
            log(f"  {what}: only {len(use)} usable - not enough" + (" (tap harder, nearer the phone)." if name == "press_to_screen" else "."))
            continue
        m = float(np.median(use))
        res[name] = m
        if name == "sound_behind_picture":
            log(f"  Part 1 ({len(use)} beats at {best:.0f} pictures a second): the sound is {abs(m):.0f} ms {'behind' if m >= 0 else 'ahead of'} the picture"
                f"  (from {min(use):.0f} to {max(use):.0f})")
        else:
            log(f"  Part 2 ({len(use)} taps at {best:.0f} pictures a second): the screen answers {m:.0f} ms after a tap  (from {min(use):.0f} to {max(use):.0f})")
    return res


def start_pattern(beats):
    """Where the phone test in a song's start pattern is in beats [(ms, rate, when)]: the first of three beats in a row 0.3 s
    apart (0.24 - 0.36 s: the time is only known to a picture or so), or None (the menu's camera test: its beats are 1 s apart)."""
    for i in range(len(beats) - 2):
        d1, d2 = beats[i + 1][2] - beats[i][2], beats[i + 2][2] - beats[i + 1][2]
        if 0.24 <= d1 <= 0.36 and 0.24 <= d2 <= 0.36:
            return i
    return None


def in_song(marks, log):
    """The phone test in a song's answer from its marks [(ms, rate)]: the median, and how much the marks agree (the middle half's
    range). Report only - see the top of the file."""
    if not marks:
        log("  No marks with a click after the start pattern. Film the whole song part of the test, sound on.")
        return {}
    best = max(r for _, r in marks)
    use = sorted(v for v, r in marks if r >= best * 0.6)
    if len(use) < 6:
        log(f"  Only {len(use)} usable marks - not enough. Film the whole test, nearer the speakers.")
        return {}
    m = float(np.median(use))
    q1, q3 = float(np.percentile(use, 25)), float(np.percentile(use, 75))
    log(f"  Across {len(use)} usable marks ({best:.0f} pictures a second), the click came {abs(m):.0f} ms "
        f"{'after' if m >= 0 else 'before'} the flash  (half of them between {q1:.0f} and {q3:.0f}; all from {use[0]:.0f} to {use[-1]:.0f})")
    if best < 100:
        log(f"  note: filmed at {best:.0f} pictures a second. Where in a picture the screen lit up depends on the camera's shutter,\n"
            f"  which the video doesn't say, so this can be off by up to about {500 / best:.0f} ms (all marks the same way - more marks\n"
            f"  don't fix it; tested on made-up videos: 24 ms came out as 32 at 60 a second, 25 at 240). Use slow motion (120 or 240).")
    if q3 - q1 > 25:
        log("  The marks disagree a lot - the sound may be stuttering, or the phone missed some flashes. Try again closer, steadier.")
    return {"in_song_sound_behind_picture": m}


def main(argv=None):
    """Command line / drag-and-drop entry: measure the video, print the answers, save them next to the game."""
    ap = argparse.ArgumentParser(description="Work out the timing offset from a slow-motion video of the camera test.")
    ap.add_argument("video", nargs="?", type=Path)
    ap.add_argument("--out", type=Path, default=Path(__file__).resolve().parent.parent / "camera_calibration.txt")
    a = ap.parse_args(argv)
    video = a.video
    if video is None:                                   # double-clicked: ask for the file
        try:
            import tkinter
            from tkinter import filedialog
            root = tkinter.Tk()
            root.withdraw()
            name = filedialog.askopenfilename(title="Choose the slow-motion video of the camera test",
                                              filetypes=[("Video", "*.mov *.mp4 *.m4v"), ("All files", "*.*")])
            root.destroy()
            video = Path(name) if name else None
        except Exception:
            video = None
        if video is None:
            print("No video chosen. Drag the video onto calibrate.bat.")
            return 1
    if not video.is_file():
        print(f"Can't find {video}")
        return 1
    try:
        res = measure(video)
    except CamError as e:
        print(f"\nNOT MEASURED: {e}")
        return 1
    if not res:
        print("\nNothing could be measured. Nothing was written.")
        return 1
    keep = {}                                           # (the other test's numbers from before stay in the file)
    if a.out.is_file():
        for ln in a.out.read_text("utf-8", "replace").splitlines():
            k, eq, v = ln.partition("=")
            if eq and not ln.startswith("#") and k not in res:
                keep[k] = v
    lines = [f"# written by calibrate.bat, last from {video.name}: milliseconds (measurements only - not a timing offset)"]
    lines += [f"{k}={v}" for k, v in keep.items()] + [f"{k}={int(round(v))}" for k, v in res.items()]
    a.out.write_text("\n".join(lines) + "\n", "utf-8")
    sb = res.get("in_song_sound_behind_picture", res.get("sound_behind_picture"))
    if sb is not None and abs(sb) > 40:
        print("\n  The sound and the picture are far apart. Lowering \"Sound delay\" on the Audio page, or wired\n"
              "  speakers / headphones instead of Bluetooth, brings them together; then run the test again.")
    elif sb is not None:
        print("\n  Sound and picture are close together: nothing to change there.")
    print(f"\nSaved to {a.out}.\nThese are measurements, not a timing offset. For the offset: play a song, then\n"
          "Tab -> Timing -> \"Use the last song's median\".")
    return 0


if __name__ == "__main__":
    sys.exit(main())
