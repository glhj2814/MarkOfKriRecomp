#!/usr/bin/env python3
"""Bring your own game: generate the Mark of Kri game code from YOUR copy of the disc.

usage: python tools/byog/byog.py "path/to/Mark of Kri, The (USA).iso"

The repository contains no game code. This script makes the missing part on your computer:

  1. checks the disc image and copies the game's executable (SCUS_971.40) out of it
  2. checks the executable's SHA-256: the port only works with that exact version
  3. builds this repository's ps2_analyzer and ps2_recomp (or uses --tools-dir)
  4. runs them: the game's MIPS code becomes about 7200 C++ files
  5. applies the port's fixes and writes sources.cmake for ps2xRuntime/CMakeLists.txt

Everything is written below generated/, build/ and original/, plus launcher.ini; git ignores them all. The files made here are derived
from the game: never commit, upload or share them. The disc image is only read.

Needs Python 3.8+ (standard library only), CMake and a C++20 compiler (Visual Studio 2022 or newer).
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
OUT = REPO / 'generated' / 'mark_of_kri'       # what CMake reads
DISC = REPO / 'original'                      # the executable: the launcher expects it in this folder,
                                              # and the game keeps its memory cards (mc0, mc1) beside it
LAUNCHER_INI = REPO / 'launcher.ini'          # read by MarkOfKriLauncher.exe --root <repository>
RUNNER = 'out/build/ps2xRuntime/Release/ps2EntryRunner.exe'  # where the CMake commands below put it
WORK = REPO / 'generated' / 'work'             # scratch, removed at the end
TOOLS_BUILD = REPO / 'build' / 'byog_tools'

ELF_NAME = 'SCUS_971.40'
ELF_SHA256 = '10eb2236a43dc07daf32cb2e9372c902811019fa898a9b3d2f59bd4b577fcb58'
# The image the port is developed with. Another image is accepted when its executable is the right one.
ISO_SHA256 = 'c3e039b928c179233378c67e483ec2b735d205b546d13cbf278801d1c633459b'

ENTRY_FILE = '_start_0x100008.cpp'
MANIFEST = 'manifest.json'
VU1_PROGRAMS, VU1_BLOCKS = 10, 1876  # in this executable; changes only when the VU1 pipeline model does
SECTOR = 2048
TABLE_CHUNK = 4000


class Error(Exception):
    pass


def say(text):
    print(f'[byog] {text}', flush=True)


# ---------------------------------------------------------------------------------------------
# Disc image
# ---------------------------------------------------------------------------------------------
def read_at(iso, offset, size):
    iso.seek(offset)
    data = iso.read(size)
    if len(data) != size:
        raise Error('the disc image ends too early: it is incomplete or damaged')
    return data


def root_files(iso):
    """{NAME: (offset, size)} for the files in the root directory of an ISO 9660 image."""
    iso.seek(16 * SECTOR)
    volume = iso.read(SECTOR)
    if len(volume) != SECTOR or volume[:6] != b'\x01CD001':
        raise Error('this is not a plain 2048-byte-per-sector .iso image '
                    '(unpack .7z/.zip and convert .cso/.chd/.bin images to .iso first)')
    record = volume[156:190]
    data = read_at(iso, int.from_bytes(record[2:6], 'little') * SECTOR,
                   int.from_bytes(record[10:14], 'little'))
    files = {}
    pos = 0
    while pos < len(data):
        length = data[pos]
        if length == 0:  # records do not cross sectors: the rest of this one is padding
            pos = (pos // SECTOR + 1) * SECTOR
            continue
        entry = data[pos:pos + length]
        pos += length
        if len(entry) < 34 or entry[25] & 2:  # directory
            continue
        name = entry[33:33 + entry[32]].decode('ascii', 'replace').split(';')[0].upper()
        files[name] = (int.from_bytes(entry[2:6], 'little') * SECTOR,
                       int.from_bytes(entry[10:14], 'little'))
    return files


def hash_file(path):
    digest = hashlib.sha256()
    size = os.path.getsize(path)
    done = shown = 0
    with open(path, 'rb') as f:
        while True:
            block = f.read(8 << 20)
            if not block:
                break
            digest.update(block)
            done += len(block)
            if done * 4 // size > shown:
                shown = done * 4 // size
                say(f'  {shown * 25}%')
    return digest.hexdigest()


def extract_elf(iso_path, check_image):
    if not iso_path.is_file():
        raise Error(f'disc image not found: {iso_path}')
    with open(iso_path, 'rb') as iso:
        files = root_files(iso)
        if ELF_NAME not in files:
            other = [n for n in files if re.fullmatch(r'S[A-Z]{3}_\d{3}\.\d{2}', n)]
            raise Error(f'{ELF_NAME} is not on this disc (found: {", ".join(other) or "no PS2 executable"}). '
                        'The port needs The Mark of Kri, USA version (SCUS-97140)')
        elf = read_at(iso, *files[ELF_NAME])
    found = hashlib.sha256(elf).hexdigest()
    if found != ELF_SHA256:
        raise Error(f'{ELF_NAME} on this disc is not the version the port was made for (patched or damaged image?)\n'
                    f'         expected SHA-256 {ELF_SHA256}\n         found            {found}')
    say(f'{ELF_NAME}: SHA-256 matches')

    if check_image:
        say('checking the whole image (skip with --skip-image-hash)')
        if hash_file(iso_path) == ISO_SHA256:
            say('disc image: SHA-256 matches')
        else:
            say('WARNING: the executable is right, but the image differs from the one the port is tested with.')
            say('         The code will build; if data is missing or damaged the game may fail later.')

    DISC.mkdir(parents=True, exist_ok=True)
    target = DISC / ELF_NAME
    target.write_bytes(elf)
    return target


# ---------------------------------------------------------------------------------------------
# Tools
# ---------------------------------------------------------------------------------------------
def run(command, log=None, cwd=None):
    if log is None:
        code = subprocess.call([str(c) for c in command], cwd=cwd)
    else:
        with open(log, 'wb') as f:
            code = subprocess.call([str(c) for c in command], cwd=cwd, stdout=f, stderr=subprocess.STDOUT)
    if code != 0:
        where = f'; see {log}' if log else ''
        raise Error(f'{Path(str(command[0])).name} failed (exit code {code}){where}')


def find_cmake(explicit):
    if explicit:
        return explicit
    found = shutil.which('cmake')
    if found:
        return found
    vswhere = Path(os.environ.get('ProgramFiles(x86)', '')) / 'Microsoft Visual Studio/Installer/vswhere.exe'
    if vswhere.is_file():
        result = subprocess.run([str(vswhere), '-latest', '-products', '*', '-utf8', '-property', 'installationPath'],
                                stdout=subprocess.PIPE, encoding='utf-8', errors='replace')
        for line in result.stdout.splitlines():
            cmake = Path(line) / 'Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe'
            if cmake.is_file():
                return str(cmake)
    raise Error('CMake not found. Install it (Visual Studio: "C++ CMake tools for Windows") or pass --cmake <path>')


def find_tool(folder, name):
    exe = name + ('.exe' if os.name == 'nt' else '')
    hits = [p for p in folder.rglob(exe) if p.is_file()]
    if not hits:
        raise Error(f'{exe} not found in {folder}')
    return max(hits, key=lambda p: p.stat().st_mtime).resolve()


def build_tools(args):
    cmake = find_cmake(args.cmake)
    say(f'building the recompiler in {TOOLS_BUILD} (the first time also downloads its libraries)')
    configure = [cmake, '-S', REPO, '-B', TOOLS_BUILD, '-DCMAKE_BUILD_TYPE=Release', '-DPS2X_BUILD_RUNTIME=OFF',
                 '-DPS2X_BUILD_TEST=OFF']
    if args.generator:
        configure += ['-G', args.generator]
    run(configure + args.cmake_arg)
    run([cmake, '--build', TOOLS_BUILD, '--config', 'Release', '--target', 'ps2_recomp', 'ps2_analyzer', '--parallel'])
    return TOOLS_BUILD


# ---------------------------------------------------------------------------------------------
# Generated code
# ---------------------------------------------------------------------------------------------
def read_text(path):
    return path.read_text(encoding='utf-8')  # any line ending -> \n


def write_text(path, text):
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)


def fix_loading_box(text):
    """DrawLoadingBox computes the size of its DMA packet as (packet end & 0xFFFFFF) - stack pointer.

    That only works when the stack is below 16 MiB; here the stack is higher, so mask both sides.
    """
    pattern = re.compile(r'(    ctx->pc = 0x2e3918u;\n)'
                         r'    SET_GPR_S32\(ctx, 2, \(int32_t\)SUB32\(GPR_U32\(ctx, 2\), GPR_U32\(ctx, 29\)\)\);\n')
    return pattern.subn(
        r'\1'
        '    // The packet pointer is an uncached alias; compare offsets in the same 24-bit address space.\n'
        '    SET_GPR_U32(ctx, 3, GPR_U32(ctx, 29) & GPR_U32(ctx, 3));\n'
        '    SET_GPR_S32(ctx, 2, (int32_t)SUB32(GPR_U32(ctx, 2), GPR_U32(ctx, 3)));\n', text)


# Function start address -> fix. A fix must match exactly once, so a recompiler change cannot drop it silently.
FIXES = {0x2e37a8: fix_loading_box}


def apply_fixes(folder):
    for address, fix in FIXES.items():
        files = list(folder.glob(f'*_0x{address:x}.cpp'))
        if len(files) != 1:
            raise Error(f'fix for 0x{address:x}: expected one generated file, found {len(files)}')
        text, count = fix(read_text(files[0]))
        if count != 1:
            raise Error(f'fix for 0x{address:x} no longer matches the generated code; tools/byog/byog.py needs an update')
        write_text(files[0], text)
    say(f'applied {len(FIXES)} port fix(es) to the generated code')


def split_table(text):
    """Split the function table initialiser: one function with ~90,000 assignments is too much for MSVC."""
    head, body = text.split('namespace {\n', 1)
    entries = re.findall(r'^ +(g_ps2RecompiledFunctionTable\[\d+\] = \w+;.*)$', body, re.M)
    if not entries or len(entries) != body.count('g_ps2RecompiledFunctionTable['):
        raise Error('register_functions.cpp does not have the expected form')
    lines = [head + 'namespace {']
    chunks = range(0, len(entries), TABLE_CHUNK)
    for n, start in enumerate(chunks, 1):
        lines.append(f'static void MarkOfKriTableChunk{n:04}() {{')
        lines += ['    ' + e for e in entries[start:start + TABLE_CHUNK]]
        lines.append('}')
    lines += ['', 'struct MarkOfKriFullTableInitializer {', '    MarkOfKriFullTableInitializer() {']
    lines += [f'        MarkOfKriTableChunk{n:04}();' for n in range(1, len(chunks) + 1)]
    lines += ['    }', '};', 'static const MarkOfKriFullTableInitializer g_markOfKriFullTableInitializer;', '}', '']
    return '// Split by tools/byog/byog.py from the generated register_functions.cpp.\n' + '\n'.join(lines), len(entries)


def generate_vu1_blocks(elf, folder):
    """Translate the VU1 microprograms inside the executable to C++ (without this VU1 is interpreted)."""
    sys.path.insert(0, str(REPO / 'ps2xRuntime' / 'tools'))
    import vu1_static_blocks
    say('translating the VU1 programs')
    try:
        programs, blocks, _ = vu1_static_blocks.generate(elf.read_bytes(), str(folder))
    except vu1_static_blocks.StaticBlocksError as e:
        raise Error(f'VU1 blocks: {e}')
    if (programs, blocks) != (VU1_PROGRAMS, VU1_BLOCKS):
        raise Error(f'VU1 blocks: expected {VU1_BLOCKS} blocks from {VU1_PROGRAMS} programs, got {blocks} from {programs}; '
                    'if the VU1 pipeline model was changed on purpose, update tools/byog/byog.py')
    return blocks


def generate(elf, tools, vu1_blocks):
    analyzer, recomp = find_tool(tools, 'ps2_analyzer'), find_tool(tools, 'ps2_recomp')
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    shutil.copyfile(elf, WORK / ELF_NAME)
    # Relative paths: nothing local ends up in the generated files, and any folder name works.
    say('analysing the executable')
    run([analyzer, ELF_NAME, 'mark_of_kri.toml'], WORK / 'analyzer.log', WORK)
    say('recompiling the game code')
    run([recomp, 'mark_of_kri.toml'], WORK / 'recomp.log', WORK)

    output, new = WORK / 'output', WORK / 'new'
    for name in ('include', 'table', 'generated'):
        (new / name).mkdir(parents=True)
    for name in ('ps2_recompiled_functions.h', 'ps2_recompiled_stubs.h'):
        shutil.move(str(output / name), str(new / 'include' / name))
    table, entries = split_table(read_text(output / 'register_functions.cpp'))
    write_text(new / 'table' / 'register_functions_full.cpp', table)
    (output / 'register_functions.cpp').unlink()
    names = sorted(p.name for p in output.glob('*.cpp'))
    if ENTRY_FILE not in names:
        raise Error(f'the recompiler did not write {ENTRY_FILE}; see {WORK / "recomp.log"}')
    for name in names:
        os.replace(output / name, new / 'generated' / name)
    apply_fixes(new / 'generated')
    vu1 = generate_vu1_blocks(elf, new / 'vu1') if vu1_blocks else 0

    write_text(new / MANIFEST, json.dumps({'elf_sha256': ELF_SHA256, 'functions': len(names),
                                           'table_entries': entries, 'vu1_blocks': vu1}, indent=2) + '\n')
    # The build looks for this file, so it is written last.
    write_text(new / 'sources.cmake',
               '# Generated by tools/byog/byog.py from your copy of the game. Do not commit or share.\n'
               'set(MARK_OF_KRI_FULL_GENERATED_SOURCES\n'
               + ''.join(f'    "${{CMAKE_CURRENT_LIST_DIR}}/generated/{n}"\n' for n in names) + ')\n')
    return new, len(names), entries


def install(new):
    if OUT.exists():
        if not (OUT / MANIFEST).is_file():
            raise Error(f'{OUT} exists but was not made by this script; move it away first')
        shutil.rmtree(OUT)
    OUT.parent.mkdir(parents=True, exist_ok=True)
    os.replace(new, OUT)


def write_launcher_ini(iso):
    """Tells the launcher where this build and the disc image are. An existing file is the user's: keep it."""
    if LAUNCHER_INI.exists():
        return
    write_text(LAUNCHER_INI, '# Mark of Kri launcher settings\n'
                             f'runner_exe={RUNNER}\ngame_dir=.\niso_path={iso.resolve()}\n')


def check_ignored():
    """In a git checkout, refuse to write game-derived files where `git add .` would pick them up."""
    git = shutil.which('git')
    if not git or not (REPO / '.git').exists():
        return
    for path in (OUT / 'sources.cmake', DISC / ELF_NAME, LAUNCHER_INI, WORK / ELF_NAME, TOOLS_BUILD / 'x'):
        code = subprocess.call([git, '-C', str(REPO), 'check-ignore', '-q', str(path)])
        if code == 1:
            raise Error(f'{path.relative_to(REPO)} is not ignored by git; see the game data part of .gitignore')


RENDERERS = {
    'all': ('OpenGL and Vulkan, switchable in the launcher', []),
    'opengl': ('OpenGL only', ['-DMOK_ENABLE_VULKAN=OFF']),
}


def choose_renderer(wanted):
    """The graphics API(s) to build: --renderer, else a question, else (no console) all of them."""
    if wanted:
        return wanted
    if not sys.stdin or not sys.stdin.isatty():
        return 'all'
    names = list(RENDERERS)
    print('Which graphics API should the game be built with?')
    for i, name in enumerate(names, 1):
        print(f'  {i}. {RENDERERS[name][0]}' + (' (default)' if i == 1 else ''))
    while True:
        answer = input('Number, or Enter for the default: ').strip()
        if not answer:
            return names[0]
        if answer.isdigit() and 1 <= int(answer) <= len(names):
            return names[int(answer) - 1]


def main():
    parser = argparse.ArgumentParser(description='Generate the Mark of Kri game code from your own disc image.')
    parser.add_argument('iso', type=Path, help='your disc image of The Mark of Kri (USA, SCUS-97140)')
    parser.add_argument('--skip-image-hash', action='store_true',
                        help='do not hash the whole image (the executable is always checked)')
    parser.add_argument('--tools-dir', type=Path, help='folder with an already built ps2_analyzer and ps2_recomp')
    parser.add_argument('--cmake', help='path to cmake')
    parser.add_argument('--generator', help='CMake generator, for example "Visual Studio 17 2022"')
    parser.add_argument('--cmake-arg', action='append', default=[], metavar='-DNAME=VALUE',
                        help='extra argument for the CMake configure step, written --cmake-arg=-DNAME=VALUE')
    parser.add_argument('--renderer', choices=list(RENDERERS), help='graphics API(s) to build; asked for when left out')
    parser.add_argument('--vu1-blocks', action='store_true',
                        help="also translate the game's VU1 programs (faster game, slower build; experimental)")
    parser.add_argument('--keep-work', action='store_true', help='keep generated/work (TOML and logs)')
    args = parser.parse_args()
    renderer = choose_renderer(args.renderer)

    try:
        check_ignored()
        elf = extract_elf(args.iso, not args.skip_image_hash)
        tools = args.tools_dir or build_tools(args)
        new, functions, entries = generate(elf, tools, args.vu1_blocks)
        install(new)
        write_launcher_ini(args.iso)
        if not args.keep_work:
            shutil.rmtree(WORK)
    except (Error, OSError) as e:
        print(f'[byog] ERROR: {e}', file=sys.stderr)
        return 1
    say(f'done: {functions} functions, {entries} table entries in {OUT}')
    say('next, from the repository folder:')
    say(' '.join(['  cmake -S . -B out/build -A x64'] + RENDERERS[renderer][1]))
    say('  cmake --build out/build --config Release --target ps2EntryRunner')
    say(f'then, from the same folder: {str(Path(RUNNER))} {elf.relative_to(REPO)} "{args.iso}"')
    say('or build the launcher and start that (see BUILDING.md)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
