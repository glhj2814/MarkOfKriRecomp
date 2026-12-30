#!/usr/bin/env python3
"""Collects the licence statements of the single-file libraries inside raylib:  python collect_raylib.py <raylib source folder>

Writes raylib-libraries.txt beside this script: the lines around every licence statement of the files that raylib compiles
in. Run it again when the raylib version changes.
"""
import re
import sys
from pathlib import Path

USED = ['cgltf.h', 'dirent.h', 'dr_flac.h', 'dr_mp3.h', 'dr_wav.h', 'glad.h', 'jar_mod.h', 'jar_xm.h', 'm3d.h', 'miniaudio.h', 'msf_gif.h',
        'par_shapes.h', 'qoa.h', 'qoaplay.c', 'qoi.h', 'rl_gputex.h', 'rprand.h', 'sdefl.h', 'sinfl.h', 'stb_image.h', 'stb_image_resize2.h',
        'stb_image_write.h', 'stb_perlin.h', 'stb_rect_pack.h', 'stb_truetype.h', 'stb_vorbis.c', 'tinyobj_loader_c.h', 'vox_loader.h']
MARK = re.compile(r'permission is hereby granted|software is available|unlicense|WTFPL|what the fuck|software is provided|permission is granted|'
                  r'dedicated all copyright|licen[cs]e: |SPDX|copyright \(c\)|copyright kevlin|public domain', re.I)

folder = Path(sys.argv[1]) / 'src' / 'external'
out = ['Licence statements of the single-file libraries compiled into raylib 5.5 (https://github.com/raysan5/raylib, src/external),',
       'copied from the files themselves by collect_raylib.py.', '']
for name in USED:
    lines = (folder / name).read_text(encoding='utf-8', errors='replace').splitlines()
    keep = set()
    for i, line in enumerate(lines):
        if MARK.search(line):
            full = re.search(r'permission is|software is', line, re.I)
            keep.update(range(max(0, i - (6 if full else 1)), min(len(lines), i + (24 if full else 2))))
    if not keep:
        sys.exit(f'{name}: no licence statement found')
    out += ['=' * 100, name, '=' * 100]
    last = None
    for i in sorted(keep):
        if last is not None and i != last + 1:
            out.append('[...]')
        out.append(lines[i].rstrip())
        last = i
    out.append('')
(Path(__file__).resolve().parent / 'raylib-libraries.txt').write_text('\n'.join(out), encoding='utf-8', newline='\n')
