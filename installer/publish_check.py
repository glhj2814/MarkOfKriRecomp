"""Finds icons and pictures that may be made from game art, by content and not by name.

  python publish_check.py <folder to publish> --own <launcher/assets>      exit code 1 when something is found

Refused: every .ico file, whatever it is called, that is not byte for byte one of the files in --own; every file in a folder
"look", "local_only" or "shortcut_icon"; PNG, BMP, JPEG and PS2 icon files that are not in --own or --allow."""
import argparse, hashlib, sys
from pathlib import Path

FOLDERS = {'look', 'local_only', 'shortcut_icon'}


def kind(data):
    count = int.from_bytes(data[4:6], 'little')
    if data[:4] == b'\0\0\1\0' and 0 < count <= 64 and len(data) >= 6 + 16 * count:
        at, size = int.from_bytes(data[18:22], 'little'), int.from_bytes(data[14:18], 'little')
        if at >= 6 + 16 * count and size > 40 and at + size <= len(data) and data[at:at + 4] in (b'\x28\0\0\0', b'\x89PNG'):
            return 'icon'
    if data[:8] == b'\x89PNG\r\n\x1a\n' or data[:3] == b'\xff\xd8\xff' or (data[:2] == b'BM' and data[6:10] == bytes(4) and int.from_bytes(data[2:6], 'little') == len(data)):
        return 'picture'
    if data[:4] == b'\0\0\1\0' and data[12:16] == b'\0\0\x80\x3f' and len(data) > 10000:
        return 'memory card icon'
    return None


def find(folder, own):
    folder, own = Path(folder), {hashlib.sha256(p.read_bytes()).digest() for o in own for p in (Path(o).rglob('*') if Path(o).is_dir() else [Path(o)]) if p.is_file()}
    bad = []
    for p in sorted(p for p in folder.rglob('*') if p.is_file()):
        name = p.relative_to(folder)
        if FOLDERS & {part.lower() for part in name.parts[:-1]}:
            bad.append((name.as_posix(), 'folder of things made from game art'))
            continue
        data = p.read_bytes()
        what = kind(data) or ('icon' if p.suffix.lower() == '.ico' else None)
        if what and hashlib.sha256(data).digest() not in own:
            bad.append((name.as_posix(), f'{what} that is not one of our own'))
    return bad


if __name__ == '__main__':
    a = argparse.ArgumentParser(); a.add_argument('folder'); a.add_argument('--own', required=True); a.add_argument('--allow', nargs='*', default=[])
    a = a.parse_args(); found = find(a.folder, [a.own, *a.allow])
    for name, why in found: print(f'NOT TO BE PUBLISHED: {name}: {why}')
    print(f'{len(found)} found'); sys.exit(1 if found else 0)
