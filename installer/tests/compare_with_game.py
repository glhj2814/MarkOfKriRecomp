#!/usr/bin/env python3
"""Looks for pieces of the game in a folder, byte by byte:  python compare_with_game.py <folder> <SCUS_971.40> [<disc image>]

build_installer.py searches for names and patterns; this compares contents with your own copy, so run it on dist/payload before
a release. Reported is every run of 48 or more equal bytes that is not just filling or a table of evenly spaced numbers. The disc image is compared by sectors.
Needs numpy. The game files are only read.
"""
import struct
import sys
from pathlib import Path

import numpy as np

RUN = 48
# Facts about the PlayStation 2 that any emulator and any game have: the addresses of the ten DMA channels, and the order of the
# blocks in a page of video memory (32 and 4 bits per pixel).
HARDWARE = [b''.join(n.to_bytes(4, 'little') for n in (0x10008000, 0x10009000, 0x1000A000, 0x1000B000, 0x1000B400, 0x1000C000, 0x1000C400,
                                                       0x1000C800, 0x1000D000, 0x1000D400)),
            bytes.fromhex('0001040510111415020306071213161708090c0d18191c1d0a0b0e0f1a1b1e1f'
                          '0002080a0103090b04060c0e05070d0f1012181a1113191b14161c1e15171d1f'),
            # 1, 10, 100, ... 1e22 as doubles: the table of David Gay's number conversion, which C libraries and Python share
            b''.join(struct.pack('<d', 10.0 ** n) for n in range(23))]


def pairs(words, step=1):
    """One number for each 16 bytes: far fewer chance hits than 8 bytes give."""
    return words[:-1:step] * np.uint64(0x9E3779B97F4A7C15) ^ words[1::step]


def runs(keys, step=2):
    """One number for each RUN (48) bytes, from the numbers of its three 16-byte parts, which lie step apart."""
    return (keys[:-2 * step] * np.uint64(0xD6E8FEB86659FD93) ^ keys[step:-step]) * np.uint64(0xA0761D6478BD642F) ^ keys[2 * step:]


def varied(block):
    return len(set(block)) >= 12


def common(block):
    """Is it a table of HARDWARE, a name from the C++ library, or only zeros and evenly spaced numbers (0, 1, 2, ... or 0x10008000, 0x10009000, ...)? Every program has such tables."""
    block = block.strip(b'\0')
    # Names inside GCC's C++ library, which the recompiler's list of library functions has too.
    if any(block in table for table in HARDWARE) or b'_type_info' in block:
        return True
    for size in (1, 2, 4):
        for start in range(size):
            part = block[start:start + (len(block) - start) // size * size]
            for order in ('<', '>'):
                n = np.frombuffer(part, f'{order}u{size}').astype(np.int64)
                if len(n) > 4 and len(set(np.diff(n))) == 1:
                    return True
    return False


def index(keys, places):
    order = np.argsort(keys, kind='stable')
    return keys[order], places[order]


def load_iso(path):
    keys, places, at = [], [], 0
    with open(path, 'rb') as f:
        while block := f.read(64 << 20):
            data = np.frombuffer(block[:len(block) // 2048 * 2048], np.uint8).reshape(-1, 2048)
            part = pairs(data[:, :RUN].copy().view('<u8').ravel(), 2).reshape(-1, 3)
            head = runs(part.ravel(), 1)[::3]
            good = (np.sort(data[:, :RUN], axis=1)[:, 1:] != np.sort(data[:, :RUN], axis=1)[:, :-1]).sum(axis=1) >= 11
            keys.append(head[good])
            places.append((np.flatnonzero(good) * 2048 + at).astype(np.int64))
            at += len(block)
    return index(np.concatenate(keys), np.concatenate(places))


def hits(data, table, whole=False):
    """Places in data whose first 16 bytes (whole: RUN bytes) have the number of a place in the table."""
    keys, places = table
    for offset in range(8):
        words = pairs(np.frombuffer(data, '<u8', (len(data) - offset) // 8, offset))
        if whole:
            words = runs(words)
        at = np.searchsorted(keys, words)
        at[at == len(keys)] = 0
        for i in np.flatnonzero(keys[at] == words):
            k = at[i]
            while k < min(len(keys), at[i] + 64) and keys[k] == words[i]:
                yield int(i) * 8 + offset, int(places[k])
                k += 1


def main():
    folder, elf = Path(sys.argv[1]), Path(sys.argv[2]).read_bytes()
    words = np.frombuffer(elf, '<u8', len(elf) // 8)
    raw = np.sort(np.lib.stride_tricks.sliding_window_view(np.frombuffer(elf, np.uint8), 16)[:-8:8], axis=1)
    keys = pairs(words)[:len(raw)]
    good = (raw[:, 1:] != raw[:, :-1]).sum(axis=1)[:len(keys)] >= 4
    elf_table = index(keys[good], (np.flatnonzero(good) * 8).astype(np.int64))
    iso, iso_table = None, None
    if len(sys.argv) > 3:
        iso = open(sys.argv[3], 'rb')
        iso_table = load_iso(sys.argv[3])
        print(f'{len(iso_table[0])} sectors of the disc image to compare')
    total = files = size = 0
    for path in sorted(p for p in folder.rglob('*') if p.is_file()):
        data = path.read_bytes()
        files, size = files + 1, size + len(data)
        if len(data) < RUN:
            continue
        end = 0
        for at, place in hits(data, elf_table):
            if data[at:at + 16] != elf[place:place + 16]:
                continue
            a, b = at, place
            while a and b and data[a - 1] == elf[b - 1]:
                a, b = a - 1, b - 1
            n = 0
            while a + n < len(data) and b + n < len(elf) and data[a + n] == elf[b + n]:
                n += 1
            if n >= RUN and varied(data[a:a + n]) and a != end and not common(data[a:a + n]):
                end, total = a, total + 1
                print(f'{path}: {n} bytes at {a:#x} are at {b:#x} of the program: {data[a:a + min(n, 80)]!r}')
        for at, place in hits(data, iso_table, True) if iso else ():
            iso.seek(place)
            if data[at:at + RUN] == iso.read(RUN) and not common(data[at:at + RUN]):
                total += 1
                print(f'{path}: {at:#x} begins like sector {place // 2048} of the disc image')
    print(f'{files} files, {size} bytes compared: {total} pieces of the game found')
    return 1 if total else 0


if __name__ == '__main__':
    sys.exit(main())
