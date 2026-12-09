#!/usr/bin/env python3
"""DDR X recomp - installer: copies what the game needs out of YOUR disc image (.iso) into
the game folder, so the game, build.bat and the song tools no longer need the .iso.

    python install.py [GAME.iso] [--to FOLDER] [--all] [--check]

  GAME.iso   your own Dance Dance Revolution X (USA, SLUS-21767) disc image. Left out: a
             window asks for it (or type the path).
  --to       where to put it (default: the "disc" folder next to this file)
  --all      also copy the files the game never uses here (the PS2 network set-up program)
  --check    after copying, read every installed sector back and compare it with the .iso

What it does, in order: checks the image really is DDR X USA, checks there is room, copies
the files (a file already there with the right size is kept, so a stopped install carries
on), and writes the list of where each file sat on the disc (disc/disc.idx, see
songtools/discfolder.py) last - a folder without that list is not used by anything.
The .iso is only ever read. Nothing outside the chosen folder is written.
"""
from __future__ import annotations

import argparse
import re
import shutil
import struct
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE / "songtools"))
import discfolder                                     # noqa: E402

SECTOR = 2048
GAME_ELF = "SLUS_217.67"                             # DDR X USA's program name (SYSTEM.CNF BOOT2 line)
# Not copied unless --all: Sony's network set-up program and its files. The game only starts
# it from the online menus, which this PC version can't use (no PS2 network adaptor); in
# logged play sessions nothing under these names was ever read.
SKIP = ("NTGUI_UC.ELF", "NTGUI/")
CHUNK = 4 * 1024 * 1024


# a problem to tell the player about (nothing was installed)
class InstallError(Exception):
    pass


def listing(f):
    """Every file and folder on an ISO9660 disc: files as (first sector, bytes, 'DIR/NAME'), folders as (first sector, bytes)."""
    # read whole sectors
    def sec(n, count=1):
        f.seek(n * SECTOR)
        return f.read(count * SECTOR)
    pvd = sec(16)
    if len(pvd) < SECTOR or pvd[1:6] != b"CD001":
        raise InstallError("That file is not a disc image (.iso).")
    total = struct.unpack_from("<I", pvd, 80)[0]
    files, dirs = [], []

    # one folder of the disc, and the folders in it
    def walk(lba, size, prefix):
        dirs.append((lba, size))
        data = sec(lba, max(1, (size + SECTOR - 1) // SECTOR))
        i = 0
        while i < len(data):
            n = data[i]
            if n == 0:
                i = (i // SECTOR + 1) * SECTOR
                continue
            name = data[i + 33:i + 33 + data[i + 32]]
            at, length = struct.unpack_from("<I", data, i + 2)[0], struct.unpack_from("<I", data, i + 10)[0]
            if name not in (b"\0", b"\1"):
                rel = prefix + name.decode("latin1").split(";")[0]
                if data[i + 25] & 2:
                    walk(at, length, rel + "/")
                else:
                    files.append((at, length, rel))
            i += n
    walk(struct.unpack_from("<I", pvd, 158)[0], struct.unpack_from("<I", pvd, 166)[0], "")
    return sorted(files), dirs, total


def ask_for_iso() -> Path | None:
    """A file window to pick the .iso (typed path if there is no window system)."""
    start = Path.home() / "Downloads"
    try:
        import tkinter
        from tkinter import filedialog
        root = tkinter.Tk()
        root.withdraw()
        root.attributes("-topmost", True)
        name = filedialog.askopenfilename(title="Choose your Dance Dance Revolution X (USA) disc image",
                                          initialdir=str(start if start.is_dir() else Path.home()),
                                          filetypes=[("Disc image", "*.iso"), ("All files", "*.*")])
        root.destroy()
        return Path(name) if name else None
    except Exception:
        try:
            name = input("Path of your Dance Dance Revolution X .iso: ").strip().strip('"')
        except EOFError:
            return None
        return Path(name) if name else None


# the whole install: check the image, copy the files, write disc.idx last; returns the folder
def install(iso: Path, dest: Path, everything=False, check=False, log=print):
    iso, dest = iso.expanduser().resolve(), dest.expanduser().resolve()
    if not iso.is_file():
        raise InstallError(f"Can't find {iso}")
    if dest == iso.parent and (dest / GAME_ELF).exists() and not (dest / discfolder.INDEX).exists():
        raise InstallError("Choose another folder: that one already holds files from the disc.")
    with open(iso, "rb") as f:                        # read only
        files, dirs, total = listing(f)
        byname = {n.upper(): (l, s) for l, s, n in files}
        if "SYSTEM.CNF" not in byname:
            raise InstallError("This disc image has no SYSTEM.CNF - it is not a PS2 game.")
        l, s = byname["SYSTEM.CNF"]
        f.seek(l * SECTOR)
        m = re.search(r"cdrom0:\\([^;\s]+)", f.read(s).decode("latin1"))
        boot = m.group(1).upper() if m else "?"
        if boot != GAME_ELF:
            raise InstallError(f"This is not Dance Dance Revolution X USA ({GAME_ELF}): the disc's program is {boot}.")
        for need in (GAME_ELF, "DATA/SYSTEM.DAT", "DATA/IMAGE.DAT", "DATA/SOUND.DAT", "DATA/MDB_X1.DAT"):
            if need not in byname:
                raise InstallError(f"The disc image is missing {need}.")
        f.seek(0, 2)
        if f.tell() < max(l + (s + SECTOR - 1) // SECTOR for l, s, _ in files) * SECTOR:
            raise InstallError("The disc image is cut short (smaller than the files it lists). Make the image again.")

        take = [x for x in files if everything or not x[2].upper().startswith(SKIP)]
        left = [x for x in files if x not in take]
        # the disc's own tables: everything before the first file, and any folder list stored later
        first = min(l for l, _, _ in files)
        meta = [(0, first)] + sorted((l, (s + SECTOR - 1) // SECTOR) for l, s in dirs if l >= first)

        dest.mkdir(parents=True, exist_ok=True)
        todo = [x for x in take if not ((dest / x[2]).is_file() and (dest / x[2]).stat().st_size == x[1])]
        need_bytes = sum(s for _, s, _ in todo) + sum(n for _, n in meta) * SECTOR
        free = shutil.disk_usage(dest).free
        if free < need_bytes + 64 * 1024 * 1024:
            raise InstallError(f"Not enough room in {dest}: {need_bytes / 1e9:.2f} GB needed, {free / 1e9:.2f} GB free.")
        index = dest / discfolder.INDEX
        if index.exists():
            index.unlink()                            # not "installed" again until every file is in place

        log(f"Installing from {iso}")
        log(f"            to   {dest}")
        log(f"{len(take)} files, {sum(s for _, s, _ in take) / 1e6:.0f} MB" +
            (f" ({len(take) - len(todo)} already there)" if len(todo) < len(take) else "") +
            (f"; {len(left)} unused files left out ({sum(s for _, s, _ in left) / 1e6:.0f} MB)" if left else ""))
        done, t0, shown = 0, time.time(), 0.0
        for l, s, name in todo:
            out = dest / name
            out.parent.mkdir(parents=True, exist_ok=True)
            tmp = out.with_name(out.name + ".part")
            f.seek(l * SECTOR)
            with open(tmp, "wb") as o:
                togo = s
                while togo:
                    b = f.read(min(CHUNK, togo))
                    if not b:
                        raise InstallError(f"The disc image ended in the middle of {name}.")
                    o.write(b)
                    togo -= len(b)
                    done += len(b)
                    if time.time() - shown > 1:
                        shown = time.time()
                        log(f"  {done * 100 // max(1, need_bytes):3d}%  {name}", end="\r", flush=True)
            if out.exists():
                out.unlink()
            tmp.rename(out)
        lines = [discfolder.MAGIC, f"total {total}",
                 f"# made by install.py from {iso.name}; first sector, bytes, offset in the file, file"]
        off = 0
        with open(dest / discfolder.LAYOUT, "wb") as o:
            for l, n in meta:
                f.seek(l * SECTOR)
                o.write(f.read(n * SECTOR))
                lines.append(f"{l}\t{n * SECTOR}\t{off}\t{discfolder.LAYOUT}")
                off += n * SECTOR
        for l, s, name in take:
            if s:
                lines.append(f"{l}\t{s}\t0\t{name}")
        for l, s, name in left:
            lines.append(f"# left out (not used by the game here): {name}, {s} bytes at sector {l}")
        for l, s, name in take:
            if (dest / name).stat().st_size != s:
                raise InstallError(f"{name} did not copy completely. Run the installer again.")
        index.write_text("\n".join(lines) + "\n", "utf-8")
        log(f"  100%  copied in {time.time() - t0:.0f} s" + " " * 40)

        if check:
            log("Checking the installed copy against the disc image...")
            with discfolder.DiscFolder(dest) as d:
                pieces = [(l * SECTOR, n * SECTOR, discfolder.LAYOUT) for l, n in meta] + [(l * SECTOR, s, n) for l, s, n in take]
                for start, size, name in pieces:      # every installed piece, read back the way the game reads it
                    f.seek(start)
                    d.seek(start)
                    togo = size
                    while togo:
                        n = min(CHUNK, togo)
                        if f.read(n) != d.read(n):
                            raise InstallError(f"{name} differs from the disc image. Run the installer again.")
                        togo -= n
            log("  every file matches.")
    return dest


# command line / double-click entry: pick the image, install, say what happened
def main(argv=None):
    ap = argparse.ArgumentParser(description="Install DDR X's files from your own disc image into the game folder.")
    ap.add_argument("iso", nargs="?", type=Path)
    ap.add_argument("--to", type=Path, default=HERE / "disc")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args(argv)
    iso = a.iso
    if iso is None:
        print("Choose your Dance Dance Revolution X (USA) disc image (.iso) in the window that opens...")
        iso = ask_for_iso()
        if iso is None:
            print("No disc image chosen - nothing was installed.")
            return 1
    try:
        dest = install(iso, a.to, a.all, a.check)
    except InstallError as e:
        print(f"\nNOT INSTALLED: {e}")
        return 1
    except OSError as e:
        print(f"\nNOT INSTALLED: {e}")
        return 1
    print(f"\nInstalled in {dest}. The game no longer needs the .iso (keep it somewhere safe).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
