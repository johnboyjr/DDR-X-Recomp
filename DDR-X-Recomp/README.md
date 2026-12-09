# DDR X Recomp (work in progress)

Turns **your own** copy of Dance Dance Revolution X (PS2, USA, SLUS-21767 v1.01) into a
native Windows program. Like the N64 recomp projects, this folder holds only our tools; the
game's code, art and sound come from your disc when you build and run it.

## What works (tested on Linux; the Windows build builds and runs - checked by you)
- Boots through the warnings, title screen, menus, style / mode / song select, and plays
  songs: arrows scroll, song music plays, the song's music video plays behind.
- Movies: the PS2's MPEG-2 decoder chip (IPU) is done in `rt/ipu.c`, so menu backgrounds
  and song videos play. (Its code tables are written out by `tools/ipu_tables.py`.)
- Buttons reach the game (keyboard, or an Xbox-style pad through XInput).
- Memory card: saves go to a folder `memcard0` next to the program (your PCSX2 cards are
  never touched).
- Sound: the game's own sound driver (SOUND\SDDRVIOP.IRX from your disc) runs in a small
  IOP interpreter, on a model of the PS2 sound chip, with its reverb (the settings are read
  from LIBSD.IRX on your disc).
- Not done / known gaps: the IPU's IDEC and PACK commands (not used so far),
  EyeToy (answered as "no camera"). Expect bugs.

## Install and build on Windows
Needs: Python 3 and Visual Studio 2022 (with "Desktop development with C++").
1. Double-click `install.bat` and choose your disc image (.iso) in the window that opens -
   or drag the .iso onto `install.bat`. It checks the image is DDR X USA, copies the files
   the game needs out of it into the `disc` folder here (about 1.4 GB: the program
   `SLUS_217.67`, the `DATA` archives, the Options / Information / Workout screens
   `DATA00-02.BIN`, the sound and pad modules), then runs `build.bat`.
   - The .iso is only read. Afterwards the game, the build and the song tools all use the
     `disc` folder, and the .iso is not needed any more (keep it somewhere safe).
   - Left out: Sony's network set-up program (`NTGUI...`, 9 MB), which the game only starts
     from the online menus. `install.bat your.iso --all` copies it too; `--check` reads the
     whole copy back and compares it with the image.
   - A stopped install can be run again: files already copied are kept.
   - The `disc` folder holds the game's own files: like `gen\`, it is yours and is not
     something to pass on.
2. `build.bat` (run by the installer; double-click it again after an update) writes C code
   into `gen\` and compiles `gen\ddrx.exe`.
   Running it again later only recompiles what changed: after a runtime update (files in
   `rt\`) it skips regenerating the game code and takes seconds, not minutes.
   Without an installed `disc` folder it looks for `SLUS_217.67` (and `DATA00-02.BIN` next
   to it) in `Downloads\Dance Dance Revolution X\extracted\`, or takes its path as an
   argument, as before.
3. Double-click `run.bat`. (It uses the `disc` folder; `run.bat path\to\SLUS_217.67
   path\to\game.iso` still runs straight from an .iso.)
   Messages go to `log.txt` (next to run.bat) - send that file if something goes wrong.

## Graphics
The game is drawn on your graphics card with OpenGL (3.3 or newer), at 2x the PS2
resolution. If OpenGL can't start, it falls back to drawing on the processor (slow) and
Lag check: the Tab menu's "Lag check" line (and a `[lag]` line in log.txt every 10 s) shows,
for the arrow presses of the last 10 seconds, about how long a press takes to reach the
screen on the PC side: how often the pads are read, the time from that read to the next
picture being shown, and how far ahead the sound is queued. The keyboard encoder's and the
screen's own delay come on top and can't be measured from here.

Precise step timing (Tab menu, on by default): the PS2 looks at the pads once a frame, so a
step used to count from the next frame after you made it - 0 to 16.7 ms late, different
every time, against a MARVELOUS window of 13.3 ms. The PC now also watches the arrows about
1000 times a second and the game judges each step at the moment the arrow really went down
(to the game's own 1/150 s, so within about 3 ms). Judgments come out more even than on the
PS2, and on average about 8 ms earlier: if you had set a timing offset for the old feel you
may want one step less. Off = the PS2's once-a-frame timing. The `[lag]` line in log.txt
says how much it moved the presses.

Ghost (Tab menu, "Ghost": Off / P2 side / P1 side): every chart you finish, on either side,
is recorded, and your best run on it (EX score: MARVELOUS 3, PERFECT 2, GREAT 1) is kept in
`ghosts\` next to the game - one best run per chart, whichever side it was played on. Set the
ghost to the side you are NOT playing (P2 side when you play P1, P1 side when you play P2).
Outside the songs the ghost's side copies your buttons, so it joins when you press START and
makes the same choices - pick VERSUS on the style screen and choose your song and difficulty
as usual. In the song the ghost replays your best run: the same judgment on every step,
pressed when you pressed it (to the frame) with the same EARLY / LATE, the same missed steps,
and the arrows held down exactly as you held them - so freeze arrows end O.K. or N.G. as
yours did (and a shock arrow you stepped on, it steps on too). Ghosts saved before this
version have no timing or holds: they hold every freeze to the end until you beat them. A
chart with no ghost yet is played all MARVELOUS. The same chart is found again in any song
wheel.

Profiles (Tab menu > Profiles): make a profile with "New profile" (type a name, Enter) and
choose one for player 1 and / or player 2 with Left / Right. A profile has its own scores -
for the game's songs and every pack - in `profiles\NAME\` and its own ghosts in
`profiles\NAME\ghosts\`. The scores in the game are those of the side you play (P1's
profile, or P2's when only P2 has one or the ghost is on the P1 side); a change shows from
the next song list (the song select reloads if it is on screen). With no profile, scores go
on the memory card as before - the card itself only ever keeps those. A new profile starts
with no scores. Playing VERSUS with a profile on each side (or a profile on one side and
none on the other), each player's records go to their own scores - the game's record keeping
is run once per player - and each player's ghost to their own profile.

log.txt says why. The title bar shows the game's own frame rate (60 = full speed) and which
renderer is in use. Options (set before run.bat, e.g. `set DDRX_SCALE=3`):
- `DDRX_SCALE=1..4` - resolution multiplier for the GPU renderer (default 2)
- `DDRX_RENDERER=sw` - use the processor renderer
- `DDRX_HRTIMER=0` - go back to waiting with Windows' plain Sleep() (1-2 ms steps). The
  default uses Windows 10's high-resolution timer so each picture comes out on time (the
  log says which is in use). Try it if the game feels less smooth after this update
- `DDRX_AUDIOMS=25` - how much sound is queued ahead, in ms (default 25). Lower = music
  closer to the picture; raise it (e.g. 40) if the sound crackles
- `DDRX_VSYNC=1` - wait for the screen refresh when showing frames (try it if scrolling
  judders; off by default)
- `DDRX_REVERB=0` - turn off the sound chip's reverb (the echo the game puts on its sound
  effects). The reverb settings are read from LIBSD.IRX on your disc.
- `DDRX_LIMITER=0` - turn off the limiter. The game's loudest moments add up past full
  volume and a real PS2 clips them (a crackle); the limiter turns the mix down smoothly for
  those moments instead. With 0 it clips like the PS2.
- `DDRX_HWBLEND=0` - turn off GPU blending (added for speed in 3D stages; the old exact
  path draws see-through triangles one at a time, which is much slower). Colours with GPU
  blending can differ by 1 step in 255, which you can't see.

The VU1 3D math runs on SSE (all four values at once). PCSX2 goes further and compiles VU1
programs to machine code; we interpret them, which is fast enough after these changes.

Timing (Tab menu → Timing): every screen and sound system adds its own delay, so on one PC
all your steps land a little late, on another a little early.
- **Timing offset** (Left / Right, 1 ms a press; -200 to +200; Enter puts it back to 0): + means you are judged that
  much earlier than you stepped (for set-ups that make you late), - the other way. It works
  together with precise step timing and is rounded to the game's own 1/150 s steps. Autoplay
  and the ghost are not moved.
- The offset moves the whole judging clock: where a press lands, and also when the game lets
  a note go as too late (more than 28 units after it). Before, only the first had it, so
  with a + offset a note could be let go a few units early while still hittable (found by a
  code review). The game has a second step judge (0x33D410), with the same timing windows,
  used only in System Link (LAN) play: the game picks it when the mode byte at 0x9AE9C4 is 5
  and a flag at 0x9AE9F4 is set, which only scene 25 does - and scene 25 is the LAN setup
  (it loads syslink/ and ux_lan_ files; traced in the code and by starting that scene in a
  test). LAN play needs the PS2 network adapter, which this build doesn't have, so that judge
  never runs here and is left as it is (no offset, no precise timing).
- **Use the last song's median**: after a song, Enter adds how early or late you were in it
  (the median of your steps: a few badly missed steps don't pull it) to the offset (once per
  song). This is the measure that counts, as it is taken in the game itself: play a song or
  two, use it, and it should end up near 0.
- **Tap test**: 20 clicks, two a second; tap an arrow or Space on each (each arrow counts on
  its own, so holding one doesn't hide taps on another; a jump is one tap). Each click counts
  once, and at least 6 different clicks need a tap. It shows how long
  after the clicks your taps came (the first 4 don't count). For your information only: it
  does not change the offset.
- **Camera test** + `calibrate.bat`: measures this PC's delays with a phone (it does not
  set the offset - see the end of this item).
  1. Set the phone to slow motion (240 a second if it has it), sound on, and hold it within
     arm's length, so it sees the game window and hears the speakers and your pad or keys.
  2. Start filming, then in the game: Tab → Timing → Camera test → Enter. The window flashes
     10 times with a click each (one a second). Then it turns dark blue: tap an arrow 10
     times, about a second apart, firmly enough to be heard - each tap flashes the window.
  3. Copy the video to the PC as it is (the original file: AirDrop / cable / iCloud "keep
     originals" - not a version already slowed down by an editing app) and drag it onto
     `calibrate.bat`. It needs Python with NumPy, and FFmpeg, like the song tools.
  4. It reports how far the sound is behind the picture and how long the screen takes to
     answer a tap (also saved in `camera_calibration.txt`). Videos the phone has already
     slowed down (30 pictures a second, the middle 2-8 times slower) are understood.
  These are measurements, not a timing offset: adding them up and using that as the offset
  was tried (+82 ms on the first PC) and was far off - the next songs came out 89 and 64 ms
  early. Use them to see whether sound and picture match (part 1 near 0 is what you want; if
  it is more than about 40 ms, lower "Sound delay" on the Audio page or use wired speakers)
  and to compare set-ups. Find the offset itself with a song's median (above).
  Good to about 5 ms on a 240-a-second video, 8 ms at 120.
- **Phone test in a song** + `calibrate.bat`: like the camera test, but inside a song, through
  the game's own picture and sound - what you really see and hear when you play (with 120 fps
  pictures, video smoothing, your sound delay and all). Enter arms it; the next song you start
  is played by autoplay (your autoplay setting comes back at the song after). 3 s in, three
  quick flashes with clicks (the start pattern), then from 5 s in up to 16 marks on autoplay's
  steps: the whole picture flashes white for 0.1 s and a click is added to the game's sound,
  both in the frame the game judges that step. Film the song part (slow motion if the phone
  has it, sound on, the screen and the speakers you play with) and drag the video onto
  `calibrate.bat`: "Across 15 usable marks, the click came 24 ms after the flash (half of them
  between ...)". Report only - it does not change the timing offset (a camera number used as
  the offset was far off once; see above). If sound and picture are far apart, "Sound delay"
  on the Audio page moves the sound. Filmed at normal speed (60 a second) the answer can be
  off by up to 8 ms, the same way for every mark (where in a picture the screen lit up depends
  on the camera's shutter); slow motion (120 / 240) is good to a few ms. Tested on made-up
  videos with a known answer (24 ms: 25 at 240 a second, 32 at 60). Checked in a song on the
  Linux build: the start pattern and 16 marks came, every click is in the game's sound, the
  software renderer draws the flash; a video made from that run's real sound and marks was
  read right (37 ms against 36.6). Not yet run on Windows, so the GPU renderer's flash (drawn
  like the timing panel) is untested.
- **Timing breakdown after songs** (on by default): when a song ends, a panel at the bottom
  of the screen shows for 15 seconds, per player who played: the average (ms early or
  late), the spread, how many steps were early / late, and a chart with a dot per step hit -
  left to right through the song, above the line early (blue), below late (red), full
  height 60 ms each way. The same numbers go to log.txt (`[timing]`). Misses are left out.
- Precise step timing (see above) is on this page too.

Video smoothing (Tab menu → Video, on by default): the song and menu videos are small (320
pixels wide) and get stretched over the whole screen. With this on, the 8x8 block edges of
their compression are softened and each screen pixel is worked out from the 16 video pixels
around it, instead of the video being drawn as big squares. It can't add detail the video
doesn't have, and nothing else is drawn differently. GPU renderer only. Off = the videos
pixel for pixel, as before.

Arrows at 120 fps (Tab menu → Video, off by default; for 120 Hz or faster screens): the
game draws 60 pictures a second. With this on, during a song an extra picture is shown half
way between each two, with the arrows moved on by half a frame, so on a 120 Hz screen they
scroll twice as smoothly. Only things that slide straight up or down (the arrows) are moved;
the step zone, dancer, judgments and the rest show as in the picture before. The extra
picture is worked out from the last two, so it adds no delay; judging and the pads are
unchanged. Needs the GPU renderer (no effect in the processor fallback). Keep VSync off with
it unless the screen really runs at 120 Hz or more (on a 60 Hz screen with VSync the extra
picture would hold up the real one). Not used on menus or videos.

120 fps arrows, one upload: each batch of shapes is sent to the graphics card once and drawn
twice (the picture, then its in-between copy); each vertex carries how far it moves in the
in-between picture, and the GPU adds that only for the copy. Before, the batch was copied,
moved on the processor and sent a second time. Checked on the Linux test build: 104
in-between pictures from 6 recorded game captures came out bit-for-bit the same as before.

Texture memory reuse: when a picture's texture has to be decoded again into a cache slot
that already holds one of the same size, the graphics card's memory for it is kept and only
filled again, instead of being thrown away and made new. The `[speed]` GPU line in log.txt
counts these ("storage kept ... /s"). Pictures are exactly the same as before.

Sound mixing: the mixer keeps a list of the 48 sound channels that may be playing and only
looks at those (the game usually plays 1 or 2 at a time), instead of checking all 48 for
every sound sample. Measured on the Linux test build: the mixer took about 20% less time
(about 240 -> 195 ns per sample). The sound is the same; only channels that have stopped are
skipped.

## Compiled 3D routines (VU1)

The PS2's 3D unit (VU1) runs small routines the game loads at run time. PCSX2 turns them
into machine code; we do the same ahead of time:

1. Play (go into songs with 3D dancers). Each time a 3D routine runs that isn't compiled
   yet, the game saves it in the `vu1progs` folder (`r_....vur` files) and writes
   "new 3D routine saved" in log.txt. These come from your own disc and stay on your PC.
2. Run build.bat again. `vu1recomp.py` turns them into C (`gen\vu1gen.h`), and those
   routines then run compiled instead of one instruction at a time.

Routines are matched by the code they actually use, so stages that load different mixes
of the game's 3D code share compiled routines; a new stage only needs another build if
it uses a routine not seen before. The log's "jobs ... % compiled" shows how much ran
compiled. Results are exactly the same as the interpreter (checked on 245,000+ jobs).
Test switches: `DDRX_VUGEN=0` interprets everything; `DDRX_VUCHECK=1` runs every job
both ways and logs any difference (slow). Older `.bin` files in vu1progs are no longer
used and can be deleted.

## Keys and pads
| PS2 | Keyboard (player 1) |
|---|---|
| D-pad | Arrow keys |
| START | Enter |
| SELECT | Backspace |
| Cross / Circle / Square / Triangle | X / S / A / D |
| L1 / R1 | Q / W |

Dance mats and other joysticks are looked for every 3 seconds (on a thread of its own, so the
game never waits for it), and each keeps its side: if player 1's mat is unplugged in Versus,
player 2's stays player 2's, and a mat plugged back in goes to the empty side. The log says
when a mat comes or goes ("[pad]").

F11 or Alt+Enter: full screen on / off (the picture keeps its 4:3 shape).
F2 / F3: next / previous song wheel (see "Song packs"); other keys can be set in the Tab menu
(under "Song wheel"; Delete = no key), e.g. a spare button on a keyboard encoder.
Tab: PC options menu (Windows). The game pauses while it is open. Video (full screen, VSync,
3D resolution), Audio (volume, reverb, limiter, sound delay), keyboard keys for player 1 and 2,
controller / dance mat buttons, centre the arrows when one player plays single (takes effect from the
next song; off in versus and double, which the game lays out itself), EARLY / LATE shown above the judgment (off, on except
MARVELOUS, or on every judgment), autoplay (all MARVELOUS, or your own mix of MARVELOUS /
PERFECT / GREAT / GOOD / MISS; freeze arrows finish O.K.), unlock (all songs, or everything), frame rate on screen (top left) and in the
title, reset controls, quit. "Unlock" goes Off -> All songs -> Everything (songs plus the game's
other unlockable extras: its whole unlock list, 127 entries). It only changes what the game sees while it's on:
your save keeps its real unlocks (overrides.txt, 'read unlock' lines). Up/Down select,
Left/Right change, Enter OK, Esc or Tab back. Choices are saved in `ddrx_settings.ini` next to
run.bat (delete it to go back to the defaults); controls set there are used instead of
controls.ini, which is never written. A `DDRX_...` switch on the command line still wins.
F12: capture for a bug report. Saves what the game draws over the next 2 frames to
capture_NN.gif in the game folder, so a picture bug can be replayed exactly. It contains the
game's own pictures: keep it for your own bug reports, don't share it publicly.

Xbox-style pads work through XInput. Dance mats, PS2-to-USB adapters and other USB
joysticks work too (first one = player 1, second = player 2). Their buttons use a guessed
default map, so set yours once:

1. Set `DDRX_PADTEST=1` before `run.bat` (in a command window: `set DDRX_PADTEST=1` then
   `run.bat`), step on each arrow, close the game, and look in log.txt. Each press is listed
   as "pressed buttonN" (a mat that acts as a joystick) or "pressed key X (code N)" (a mat
   that acts as a keyboard).
2. Make a file `controls.ini` next to run.bat, one line per arrow/button:
   - joystick-type mat: `button13=UP`, `button14=RIGHT`, `button15=DOWN`, `button16=LEFT`,
     `button10=START`, `button3=CROSS`
   - keyboard-type mat: `key_W=UP`, `key_D=RIGHT`, `key_S=DOWN`, `key_A=LEFT`,
     `key_ENTER=START`; for player 2 use `key2_` (e.g. `key2_NUMPAD8=UP`)

   Button names: UP DOWN LEFT RIGHT START SELECT CROSS CIRCLE SQUARE TRIANGLE L1 R1 L2 R2
   NONE. Key names: A-Z, 0-9, F1-F12, NUMPAD0-NUMPAD9, UP DOWN LEFT RIGHT ENTER SPACE
   BACKSPACE TAB ESC SHIFT CTRL, or CODEn with the code from the log. A key you set
   replaces its default.

## Pad lights (Ultimarc boards)

Arrows can light up while they are stepped on (and, with Autoplay on, as autoplay steps on
them: each press lights for 1/8 s), through an Ultimarc light board: I-PAC
Ultimate I/O, PacLED64, NanoLED, PacDrive or U-HID. Tab > "Pad lights (Ultimarc board)":

- "Board" shows what was found (Enter looks again).
- Each arrow (player 1 and 2: Left, Down, Up, Right) gets a pin number: Left/Right change it,
  Enter sets it to "none". While an arrow is highlighted its light stays on, so you can step
  through the pins until the right lamp lights.
- On the I-PAC Ultimate I/O, PacLED64 and NanoLED only the pins you map are written; anything
  else on the board is left alone. A **PacDrive** (and U-HID) can only be set all 16 outputs
  at once, so its outputs that aren't mapped to an arrow are switched off when the game
  starts using the board - don't wire other lamps you want on to the same PacDrive. A
  PacDrive is on/off only (no brightness) and has 16 outputs, so pins 1-16; pin 1 is the
  SDK's output 0 (assumed to be the board's first output - the test light shows it).

The pin numbers are saved in `ddrx_settings.ini` (`light_p1_left=...`). Status: written from
Ultimarc's published SDK source, **not yet tested on a real board**. `log.txt` has `[lights]`
lines saying which board was found. An Ultimate I/O in Xbox (XInput) mode has no light output;
use its keyboard or gamepad mode.

## Scores when a pack changes
Scores are kept per wheel and per song-table slot. Rebuilding a pack (a new converter version,
or songs added to or removed from it) no longer moves songs: every song that was in the pack
keeps its slot, new songs take free slots (ones that never had a song first), and a pack that
grows past 75 songs keeps its first wheel's name ("Pack", then "Pack (2)"). Before, songs were
put in name order every time, so adding "Alpha" moved "Bravo" onto "Charlie's" slot - and
its scores. Wheel files now carry a key for each song (from its folder path in the pack) and
the scores files remember the keys they were saved with, so when the game reads a scores file
- for every profile - each song's records go to wherever that song is now, and a slot holding
a song new to it starts blank. Packs built before this are matched to their old slots by
title on their first rebuild (converter 10; automatic). A song placed in a slot that was empty
when the scores were last saved also starts blank (fixed after a review: it could keep a
removed song's old record).

Changing profile saves the current profile's unsaved scores first. If a save fails, the
profile is not changed (log.txt: "[profile] NOT CHANGED", and a note on screen), so a new
record held only in memory isn't lost; the change is tried again at the next song list. Tested on the Linux build: a song
moved from slot 5 to 1 kept its score, a reused slot started blank, old scores files load as
they were.

## Precise step timing in Double
With both pads in use (Double), the step's correction now comes from the press that really
went down last, measured from the latest pad read. Before, each pad's press was timed from its
own read, so a press read a frame earlier on the other pad could look newer and take away
the correction (up to 2 units, 13 ms). Found by a code review; tested with the reviewer's case.

## Keys sharing a button
Two keys can be set to the same button (controls.ini). The button is held while any of its
keys is down: letting go of one while the other is still held no longer lets go of the
button (before, holding Left with the arrow key and tapping A, also on Left, dropped Left -
an NG in a freeze). Found by a code review; checked by running the key handling on its own.

## Find a song
Tab menu, "Find a song": type part of a title (capitals, spaces and punctuation don't
matter: "put em up" finds "Put 'Em Up"). Every wheel is searched - the game's own songs and
your packs - and each match shows which wheel it is on. Up/Down to pick, Enter to go: the
game switches to that song's wheel and the song select screen starts on the song (if it is on
screen it reloads, as after F2). Picked from anywhere else, it happens the next time the song
select comes up. A song that is locked on your memory card can't be put under the cursor: the
screen then says so (turn on "Unlock" in the Tab menu to show every song). Typing needs a
keyboard; a controller can move through the list. More than 18 matches: Left/Right (or the
"Next page" / "Previous page" lines) go through them a page at a time.

Japanese and other non-English titles: packs converted from now on (converter 8, wheel file
version 3) keep each song's real title (shown in the list as the song file has it) and a
second name to search by - the song file's romaji (#TITLETRANSLIT), or, if it has none, the
song's folder name. Typing in the menu is plain letters, so a Japanese title is found by its
romaji (when the song file gives one) or by its folder name; full-width letters count as normal ones. Packs converted before are rebuilt
automatically the next time the songs are scanned (they had stored such titles as "?").
A pack rebuilt while the game runs is read again the next time the wheels are looked at (F2,
Find a song); the wheel you are on is read again once you switch away from it. Note: on
Windows a pack can't be rebuilt while the game is running if its wheel file is already in the
game's list - Windows won't replace a file another program has open - so close the game
first for that (new packs are fine).

How it works: the pack titles are in the wheel files; the game's own titles are read from the
game program in memory at start-up (76 of 77 - one song, code "sunk", has no title next to
its code and is listed by that code). The song select keeps its song list and cursor in a
structure the game makes when the screen starts; a pointer to it was found at 0x4EC9B0
(MEASURED on the Linux test build with this disc, SLUS-21767). The cursor is not written
directly: that moved the preview and the song details but not the wheel picture (the first
version did that - fixed). Instead the runtime holds Right or Left for you (the shorter way
round) until the game's cursor is on the song, then taps the last two, so the game scrolls the
wheel itself. Expect a few seconds: the screen ignores buttons while it opens, then scrolls
about 5 songs a second. Pressing arrows yourself while it scrolls can make it take longer.
Tested on the Linux build with a copy of a memory card with Unlock on (78 songs): Saturn,
place 44, reached in 11 s without going past.

## Song packs (extra song wheels)

StepMania packs (.sm / .ssc songs with their music) can be played as extra song wheels.

1. Put a pack - the zip as downloaded, or a folder - in `songs\` next to run.bat.
2. Start the game with run.bat. New packs are converted first (a minute or so per 10 songs;
   needs Python with NumPy - `py -m pip install numpy` - and FFmpeg on the PATH). Each pack
   becomes one file in `wheels\`; a note `NAME.done` (or `NAME.failed`, with the reason) is
   left in `songs\`. Delete a `.failed` note to try that pack again.
3. In the game, **F2** = next wheel, **F3** = previous wheel (also in the Tab menu). On the
   song select screen the list reloads with the new wheel and the new song's preview starts;
   anywhere else the change shows
   the next time the song list comes up. The wheel in use is remembered for the next start.

This build has no song downloader: get packs yourself and put the zip (or folder) in `songs\`.

What a wheel is: the game has 77 song slots. A pack's songs take the place of the game's
songs in those slots while that wheel is selected (charts, music, preview, title, BPM,
difficulty ratings, banner if the pack has one); slots the pack doesn't fill are hidden.
One wheel holds 75 songs, so a bigger pack becomes "NAME (1)", "NAME (2)" ... - any number
of wheels can be installed. All difficulties are converted, Challenge included (tested).
Slot 49 is the game's SUNKiSS DROP ~Alison Side~, which the game swaps for its hidden
Japanese or English version when picked; while a pack wheel has a song there, that swap is
turned off (`overrides.txt`, `branch sunk`), so the pack song plays. Before this fix the
song in slot 49 (the 50th song of a big wheel) showed its banner but played SUNKiSS DROP.
Your disc image is never changed: a wheel file only holds the differences (`rt/wheels.c`,
`songtools/ddrx_wheels.py`).

Scores: every pack keeps its own high scores, grades and clear lamps, in
`wheels\NAME.scores` next to its wheel file. The memory card only ever holds the game's own
songs' scores, so a pack song never overwrites the score of the song whose slot it uses, and
deleting a pack's `.scores` file resets just that pack. (While you play a pack, the game's
score tables are swapped for the pack's; when the game saves, the pack's go to its file and
the stock ones to the card.) Before the first pack is used the memory card folder is also
copied once to `memcard0_before_wheels`.

Not done yet / to know:
- Background videos: if a simfile has a video (named in its `#BGCHANGES`, or a video file
  in its folder), it is converted to the game's video format (448x336, 30 frames/s, MPEG-2,
  4 Mbit/s - about 30 MB per minute, added to the wheel file) and played behind the arrows.
  A video shorter than the song repeats. Every song in a wheel can have its video: the game
  has only 19 video files, so songs share them, and as a song starts the game is pointed at
  that song's own video (overrides.txt, 'read movie'). Songs without a video use the normal
  dance stage. While converting, each video shows its progress; a video ffmpeg can't read, or
  that takes far too long, is left out and the song keeps the normal stage. Tested on Linux with a generated test video in a slot that had a stock video
  and in one that had none; not yet tested with a real simfile video, and how exactly the
  video lines up with the music is not measured.
- Titles and artists in Japanese, Korean, Chinese or with symbols (☆, ～) are drawn with a
  Windows font that has those characters (Meiryo, Yu Gothic, MS Gothic, Malgun Gothic,
  Microsoft YaHei or Segoe UI Symbol - the first one installed that has them all); plain
  titles still use Arial Bold. A simfile's romanized title (#TITLETRANSLIT) is still used
  when it has one.
- Groove radar: worked out from each converted chart. Voltage, stream and air use the same
  rules as the game's own charts (checked against all 568 of them: 89-99% exact), freeze
  nearly (79% exact, the rest close); chaos is an approximation fitted to the game's values.
- Mines become DDR X shock arrows, each on its own panel - including single mines, which the
  game's own charts never have (it only uses whole rows) but draws and judges fine: the
  converter codes the panel into the step's position (moves it by a few milliseconds at
  most) and the recomp marks only that panel when the chart loads (`rt/rt.c`,
  shock_fixup; only while a song wheel is selected). A mine inside a freeze on the same
  panel is left out. Ordinary jumps on all four panels stay normal jumps (before, the game
  would have taken them for shock arrows). Autoplay doesn't step on shock arrows. Tested
  on Linux with a test song; `--shock all|any|ignore` gives the older behaviour.
- `recomp.py` - recompiles SLUS_217.67 into C (8,547 functions, 367 switch tables), plus the
  three overlays DATA00-02.BIN (119 + 158 + 215 functions) that the game loads for Options,
  Information and Workout Mode.
  `overrides.txt` lists game functions the runtime replaces, with the reason for each.
- `rt/` - the runtime standing in for the PS2:
  - `rt.c kernel.c hw.c cpu2.c` - memory, kernel calls, timers, CPU extras
  - `iop.c cdvd.c mc.c` - IOP side: SIF RPC, disc reads from your ISO, pad, memory card
  - `iopcpu.c spu2.c` - IOP interpreter for the sound driver, libsd and the sound chip
  - `dma.c vu1.c gs.c` - DMA, VIF1, VU1, graphics chip
  - `plat_win32.c` (window, keyboard/XInput, waveOut sound) / `plat_posix.c` (Linux test)

Difficulties on song select follow what is really in the converted song: a chart the song
doesn't have, or a Challenge left out because the song had too many notes for the game, is
rated 0 and not offered (the way DDR X's own songs mark a difficulty they lack - in all 77 of
them a rating is there exactly when the chart is); a slot that had to be given an easier chart
to fit shows that chart's rating. A Beginner chart is only put in when the song has one. A
stand-in chart never puts second-pad arrows in a single chart (a double chart standing in for
a single is folded onto one pad). Before, the ratings came from the simfile, so song select
could offer a Challenge 19 that wasn't there, or show Expert 12 for a slot playing the
Beginner chart. Wheels built before this keep that until rebuilt.

Wheel names: each pack's wheels get names no other pack's have (a name already taken gets
" - 2"), and keep them when the pack is converted again, so its scores stay with it
(`wheels/wheel_sources.txt` notes which pack made which wheel). A pack too big for one wheel
is built whole before any of its wheels is replaced, so a failed rebuild leaves the old
wheels as they were; a wheel a pack no longer needs is set aside as `NAME.ddrxwheel.old`.

Charts with timing of their own (.ssc "split timing"): a chart that has its own BPMS,
STOPS, DELAYS or OFFSET plays to that timing. The converted song is built on the timing
most of its charts use; a chart with another timing has its notes moved so each lands at
the right moment (it then scrolls at the song's speed rather than its own). A chart with
WARPS is left out (the game's format can't show them); before, the whole song was refused.
Before this, a DELAYS written in one chart was applied to every chart, and BPM changes
written only in the charts were ignored - e.g. "Springtime" had its last 143 notes up to
2.3 s early. .ssc files older than version 0.70 keep ignoring chart timing, as StepMania does.
When such a chart's notes are moved, a one-panel shock arrow keeps its panel (the panel is
written into the step after the move; before, the move could change it - e.g. Left became
Down), and when freeze ends meet a step, only the panel that has the step loses its freeze end
(before, every freeze ending there lost it). Converter 9: packs are rebuilt automatically.

## Where things are (every file has notes at its top and on its functions)

| File | What it is |
|---|---|
| `build.bat`, `run.bat` | build the game from your disc's program, start it |
| `recomp.py` | turns the game's PS2 program into C (`gen\`); `overrides.txt` lists the places where our code steps in |
| `vu1recomp.py` | turns the 3D unit's routines the game has run (`vu1progs\`, saved on your PC) into C |
| `rt\rt.h`, `rt\rt.c` | the core: memory, calls, CPU helpers - and the small game hooks (unlock all, autoplay, EARLY / LATE, centred arrows, one-panel shock arrows, precise step timing, the ghost) |
| `rt\kernel.c` | the PS2's kernel calls: threads, semaphores, interrupts, VBlank, alarms |
| `rt\hw.c`, `rt\dma.c` | hardware registers and timers; the DMA controller and VIF1 |
| `rt\cpu2.c`, `rt\vu1.c` | the CPU's special instruction sets (COP0, VU0, MMI); the 3D unit VU1 |
| `rt\gs.c`, `rt\gs_gl.h`, `rt\glapi.h` | the graphics chip: software renderer, GPU (OpenGL) renderer, the OpenGL functions used |
| `rt\ipu.c`, `rt\ipu_tables.h` | the MPEG-2 movie decoder chip and its code tables |
| `rt\iop.c`, `rt\iopcpu.c`, `rt\spu2.c` | the second processor's services in C; the interpreter that runs the game's own sound driver; the sound chip |
| `rt\cdvd.c`, `rt\mc.c` | the disc (your ISO, read only); the memory card (the `memcard0` folder) |
| `rt\wheels.c` | extra song wheels (converted packs) |
| `rt\lights.c` | pad lights on Ultimarc boards |
| `rt\plat.h`, `rt\plat_win32.c`, `rt\plat_posix.c` | window, keys and pads, sound card, the Tab menu (Windows); the Linux test version |
| `songtools\ddrx_wheels.py` | StepMania pack -> wheel file (charts, music, banners, videos, shock arrows) |
| `songtools\ddrx_converter.py`, `sn2.py`, `sm2ddr.py` | the converter library the two above are built on |

Saves: the memory card's files are written to a `.saving` copy first and only replace the
old file when every byte went through, so a full drive or a failed write leaves the old save
as it was, and the game is told the save failed. Profile scores and ghosts are written the
same way (put in place in one step), and a failure is logged with "SAVE FAILED".

Made on your PC and never shipped: `gen\` (the game's code as C and `ddrx.exe`), `vu1progs\`,
`wheels\`, `memcard0\`, `log.txt`, `build_log.txt`, `ddrx_settings.ini`, captures.

## Debug switches (environment variables)
`DDRX_SHOWFPS=0` hides the frame rate in the top left corner; `DDRX_UNLOCKALL=1` = "Unlock: All songs", `=2` = "Everything"; `DDRX_CENTER=1` = centre the arrows (1 player); `DDRX_EARLYLATE=0/1/2` = EARLY / LATE off / on / on for MARVELOUS too; `DDRX_AUTOPLAY=1` (all MARVELOUS) or
`DDRX_AUTOPLAY=60,30,10,0,0` (shares of MARVELOUS, PERFECT, GREAT, GOOD, MISS) = Autoplay.
`DDRX_FRAMES=dir DDRX_EVERY=60` save the picture every 60 frames, `DDRX_SIFLOG=1` IOP replies,
`DDRX_SDLOG=1` sound driver calls, `DDRX_IOPLOG=1` IOP threads, `DDRX_WAV=file.wav` (Linux)
writes the sound, `DDRX_MEMCARD=dir` another memory-card folder,
`DDRX_INPUT=frame:mask,...` scripted button presses.
`DDRX_AUDIOTHREAD=0` hands sound to the sound card on the game's own thread, as before (the
default uses a sound thread of its own, so a slow sound driver can't hold up the picture).
`DDRX_MCFAIL=1` (test) makes every memory-card save fail, to see what the game does.
A save that can't move to the right place in its file (a failed seek) also counts as a
failed save: the game is told, and the old save file is kept.

Sound problems in log.txt: every 10 s a `[speed] sound lost:` line gives the sound thrown
away because every buffer was still busy, the sound the sound card refused, and how many
times it ran out (a gap) - so a skip you heard can be matched to a real drop. The first 50
of each are also logged with the time they happened. If the sound card refuses to pause or
play again, that is logged and tried again after 10 ms, then up to 500 ms apart; the game
only counts the sound as playing once the card has accepted.

## Linux test build
    python3 recomp.py path/to/SLUS_217.67 gen/ && cp rt/* gen/ && cd gen
    gcc -O1 -w -fno-strict-aliasing -I. -DHAVE_X11 $(cat files.txt) rt.c kernel.c hw.c cpu2.c iop.c cdvd.c dma.c vu1.c gs.c mc.c iopcpu.c spu2.c plat_posix.c -o ddrx -lm -lX11
    ./ddrx path/to/SLUS_217.67 path/to/DDRX.iso
