#!/usr/bin/env python3
"""DDR X recomp - the installed disc folder (made by install.py from the player's own ISO).

The game and the song tools read the disc by sector number. An installed folder holds the
disc's files as ordinary files plus a list of where each one sat on the disc, so both can go
on reading "sectors" without the ISO:

    disc/disc.idx       the list (text). First line DDRXDISC1, then "total N" (sectors on
                        the disc), then one line per piece:  first sector, bytes, offset in
                        the file, file name (tab separated). Lines starting with # are notes.
    disc/_layout.bin    the disc's own tables (volume descriptor, folders), so file names
                        can still be looked up the way the game does it
    disc/SLUS_217.67, disc/DATA/..., disc/IRX/...   the files, unchanged

A sector no piece covers (a file that was left out, the gaps between files) reads as zeros.
The C side of this is in rt/cdvd.c (same format, keep the two in step).
"""
from __future__ import annotations

import bisect
from pathlib import Path

SECTOR = 2048
MAGIC = "DDRXDISC1"
INDEX = "disc.idx"
LAYOUT = "_layout.bin"


def index_of(path) -> Path | None:
    """The disc.idx of an installed folder (given the folder or the file itself), or None."""
    p = Path(path)
    if p.is_dir() and (p / INDEX).is_file():
        return p / INDEX
    if p.is_file() and p.name.lower() == INDEX:
        return p
    return None


def is_disc(path) -> bool:
    """True for something the tools can read as the game disc: an .iso or an installed folder."""
    return index_of(path) is not None or Path(path).is_file()


class DiscFolder:
    """An installed folder, read like the disc image it came from (seek / tell / read only)."""

    # read disc.idx: the list of pieces, sorted by where they sat on the disc
    def __init__(self, path):
        idx = index_of(path)
        if idx is None:
            raise FileNotFoundError(f"{path} is not an installed disc folder (no {INDEX})")
        self.root = idx.parent
        lines = idx.read_text("utf-8").splitlines()
        if not lines or lines[0].strip() != MAGIC:
            raise ValueError(f"{idx} is not a {MAGIC} list")
        self.total = 0
        pieces = []                                  # (first byte on the disc, bytes, offset in file, name)
        for ln in lines[1:]:
            if not ln.strip() or ln.startswith("#"):
                continue
            if ln.startswith("total "):
                self.total = int(ln.split()[1])
                continue
            lsn, size, off, name = ln.split("\t", 3)
            pieces.append((int(lsn) * SECTOR, int(size), int(off), name))
        pieces.sort()
        self.pieces = pieces
        self.starts = [p[0] for p in pieces]
        self.size = self.total * SECTOR
        self.pos = 0
        self._open = {}

    # an installed file, opened once and kept open
    def _file(self, name):
        f = self._open.get(name)
        if f is None:
            f = self._open[name] = open(self.root / name, "rb")
        return f

    # file-like seek / tell over the whole disc
    def seek(self, off, whence=0):
        self.pos = off if whence == 0 else (self.pos + off if whence == 1 else self.size + off)
        return self.pos

    def tell(self):
        return self.pos

    # n bytes from the current place: taken from the files that cover it, zeros in between
    def read(self, n=-1):
        if n is None or n < 0:
            n = max(0, self.size - self.pos)
        n = max(0, min(n, self.size - self.pos))
        out = bytearray(n)                           # gaps stay zero
        a, b = self.pos, self.pos + n
        i = max(0, bisect.bisect_right(self.starts, a) - 1)
        while i < len(self.pieces) and self.pieces[i][0] < b:
            start, size, off, name = self.pieces[i]
            lo, hi = max(a, start), min(b, start + size)
            if lo < hi:
                f = self._file(name)
                f.seek(off + lo - start)
                data = f.read(hi - lo)
                out[lo - a:lo - a + len(data)] = data
            i += 1
        self.pos = b
        return bytes(out)

    # close the installed files
    def close(self):
        for f in self._open.values():
            f.close()
        self._open = {}

    # usable in a "with" block
    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()


def open_disc(path):
    """Open the game disc for reading: an installed folder or an .iso, used the same way."""
    if index_of(path) is not None:
        return DiscFolder(path)
    return open(path, "rb")
