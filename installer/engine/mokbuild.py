#!/usr/bin/env python3
"""Builds the game code on the player's PC, from the player's own copy of the game.

  mokbuild.py check  --source <iso or SCUS_971.40>              is this copy usable?
  mokbuild.py build  --source <iso or SCUS_971.40> [options]    check, recompile, compile, install
  mokbuild.py status                                            is the game built and up to date?
  mokbuild.py verify                                            are the installed program files intact?
  mokbuild.py clean                                             delete the work folder (never saves or settings)
  mokbuild.py renderer [--set <list>] [--check <file>]          put another ps2EntryRunner.exe in: seconds, no compiling, no internet
  mokbuild.py unshortcut                                        remove the desktop shortcut this install made (uninstaller)

Options: --root <install folder>  --json (one JSON object per line, for the setup window)  --dry-run (build: check everything,
print the plan, write nothing)  --jobs N  --no-vu1  --keep-work  --quick (do not hash the whole image)
--shortcut yes|no (a desktop shortcut once the game is built; without it the choice stored in setup.ini counts)

It uses no network. A build that was stopped or failed goes on where it was: finished pieces are kept in work/.

Exit codes: 0 done, 2 wrong use, 3 the game copy is not usable, 4 not enough disk space, 5 program files damaged or missing,
6 a build step failed, 7 the game is running, 8 a folder or file cannot be written, 9 another build is running, 10 unknown renderer.

Folders below --root: app/ (exe, launcher, mok_game.dll), kit/ (compiler and our sources), data/ (launcher.ini's game folder:
settings, original/ with the executable and the memory cards), work/ (scratch). setup.ini: the desktop shortcut and the renderers.

--set: vulkan, d3d11, both with a comma, cpu (the processor renderer alone, which every build has), or auto (what a check of
this PC recommends). Without it the stored choice is kept, or made as with auto. --check: the answer of MokPcCheck.exe
--format ini, if it ran already.
"""
import argparse
import concurrent.futures
import ctypes
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import traceback
from pathlib import Path

sys.dont_write_bytecode = True

UNITY = 24                    # generated functions compiled together
BIG_SOURCE = 400 * 1024       # a file this large is compiled on its own
VU_PARTS = 24
WORK_BYTES = 1200 << 20       # peak size of work/ (see DESIGN.md)
JOB_BYTES = 700 << 20         # memory allowed for one compiler process
TARGET_FLAGS = ['--target=x86_64-pc-windows-msvc', '-std=c++20', '-O2', '-msse4.1', '-ffreestanding', '-nostdinc++', '-nostdlibinc',
                '-fms-extensions', '-fms-compatibility', '-fno-exceptions', '-fno-rtti', '-fno-threadsafe-statics',
                '-funwind-tables', '-fno-stack-protector',
                # The recompiled code is written for a compiler without these assumptions.
                '-fno-strict-aliasing', '-fwrapv', '-fno-delete-null-pointer-checks',
                # The same float results as the tested compiler: no fused operations, no reordering.
                '-ffp-contract=off', '-fno-math-errno', '-w']
VU_FLAGS = ['-frounding-math']  # VU1 code runs with the rounding mode set to "toward zero"


class BuildError(Exception):
    def __init__(self, code, message, hint=''):
        super().__init__(message)
        self.code, self.message, self.hint = code, message, hint


class Output:
    """Progress for a person or, with --json, for the setup window; everything also goes to the log file."""

    def __init__(self, as_json):
        self.as_json, self.file, self.last, self.lock = as_json, None, None, threading.Lock()

    def open_log(self, folder):
        folder.mkdir(parents=True, exist_ok=True)
        for old in sorted(folder.glob('build_*.log'))[:-9]:
            try:
                old.unlink()
            except OSError:
                pass
        self.file = open(folder / time.strftime('build_%Y%m%d_%H%M%S.log'), 'w', encoding='utf-8', errors='replace')
        return self.file.name

    def close(self):
        with self.lock:
            if self.file:
                self.file.close()
                self.file = None

    def emit(self, event, **values):
        with self.lock:
            if self.file and event != 'progress':
                self.file.write(time.strftime('%H:%M:%S ') + event + ' ' + ' '.join(f'{k}={v}' for k, v in values.items()) + '\n')
                self.file.flush()
            if self.as_json:
                print(json.dumps({'event': event, **values}, ensure_ascii=True), flush=True)
            elif event == 'step':
                print(f'[{values["n"]}/{values["of"]}] {values["text"]}', flush=True)
            elif event in ('info', 'warning', 'plan'):
                print(('WARNING: ' if event == 'warning' else '  ') + values['text'], flush=True)

    def progress(self, done, total, what=''):
        percent = min(100, int(done * 100 / max(total, 1)))
        with self.lock:
            if (percent, what) == self.last:
                return
            self.last = (percent, what)
        if self.as_json:
            self.emit('progress', percent=percent, text=what)
        elif percent % 10 == 0:
            print(f'    {percent}% {what}', flush=True)


OUT = Output(False)


def replace(source, target, seconds=20):
    """os.replace, but patient: a virus scanner or the search index often still reads files that were just written, and then
    Windows refuses to rename them or their folder."""
    end = time.monotonic() + seconds
    while True:
        try:
            return os.replace(source, target)
        except PermissionError:
            if time.monotonic() > end:
                raise
            time.sleep(0.25)


class PatientOs:
    """The os module for byog.py, which renames thousands of files, with the patient replace."""
    replace = staticmethod(replace)

    def __getattr__(self, name):
        return getattr(os, name)


# ---- the player's copy ------------------------------------------------------------------------
def load_byog(kit):
    path = kit / 'tools' / 'byog' / 'byog.py'
    if not path.is_file():
        raise BuildError(5, f'A program file is missing: {path}', 'Run the installer again.')
    sys.path.insert(0, str(path.parent))
    import byog
    byog.REPO = kit  # where it finds ps2xRuntime/tools
    byog.os = PatientOs()
    byog.say = lambda text: OUT.emit('info', text=text.strip())
    # The VU1 generator prints a line of its own; stdout is for the events only.
    sys.path.insert(0, str(kit / 'ps2xRuntime' / 'tools'))
    try:
        import vu1_static_blocks
        vu1_static_blocks.print = lambda *text, **_: byog.say(' '.join(map(str, text)))
    except ImportError:
        pass  # byog.generate says what is missing
    return byog


CONVERT = 'Convert it to a plain .iso first (2048 bytes per sector).'
KNOWN_FILES = [  # (offset, magic, message)
    (0, b'MComprHD', 'This is a compressed .chd image. ' + CONVERT),
    (0, b'CISO', 'This is a compressed .cso image. ' + CONVERT),
    (0, b'ZISO', 'This is a compressed .zso image. ' + CONVERT),
    (0, b'\0' + b'\xff' * 10 + b'\0', 'This is a raw .bin image (2352 bytes per sector). ' + CONVERT),
    (0, b"7z\xbc\xaf'\x1c", 'This is a .7z archive. Unpack it and choose the .iso inside.'),
    (0, b'PK\x03\x04', 'This is a .zip archive. Unpack it and choose the .iso inside.'),
    (0, b'Rar!', 'This is a .rar archive. Unpack it and choose the .iso inside.'),
]
NEEDED = 'The port needs The Mark of Kri, USA version (SCUS-97140).'


class Source:
    def __init__(self):
        self.elf = b''
        self.iso = None      # the disc image, when there is one
        self.warnings = []


def read_source(byog, path, quick):
    """Checks the copy and returns the executable. The file is only read."""
    if path.is_dir():
        raise BuildError(3, f'{path} is a folder. Choose the .iso disc image itself.')
    try:
        size = path.stat().st_size
        with open(path, 'rb') as f:
            head = f.read(16)
    except OSError as e:
        raise BuildError(3, f'The file cannot be opened: {path} ({e.strerror})')
    source = Source()
    if head[:4] == b'\x7fELF':
        if size > 64 << 20:
            raise BuildError(3, 'This program file is far too large to be the one of the game. ' + NEEDED)
        source.elf = path.read_bytes()
        if hashlib.sha256(source.elf).hexdigest() != byog.ELF_SHA256:
            raise BuildError(3, 'This is not the unmodified SCUS_971.40 the port was made for. ' + NEEDED)
        source.warnings.append('This file is only the program of the game. It is enough to build, but not to play: the levels, '
                               'sound and movies are read from the disc while you play. The launcher will ask for your .iso image.')
        return source
    for offset, magic, message in KNOWN_FILES:
        if head[offset:offset + len(magic)] == magic:
            raise BuildError(3, message)
    try:
        with open(path, 'rb') as iso:
            files = byog.root_files(iso)
            if byog.ELF_NAME not in files:
                other = [n for n in files if re.fullmatch(r'S[A-Z]{3}_\d{3}\.\d{2}', n)]
                raise BuildError(3, f'This is another game or another region (found {", ".join(other)}). ' + NEEDED if other
                                 else 'This is not a PlayStation 2 game disc. ' + NEEDED)
            offset, length = files[byog.ELF_NAME]
            if length > 64 << 20:
                raise BuildError(3, 'The file list of this disc image is damaged.')
            source.elf = byog.read_at(iso, offset, length)
    except byog.Error as e:
        raise BuildError(3, str(e)[0].upper() + str(e)[1:] + '.', 'Make the image from your disc again.')
    except OSError as e:
        raise BuildError(3, f'The disc image cannot be read ({e.strerror}).', 'Make the image from your disc again.')
    if hashlib.sha256(source.elf).hexdigest() != byog.ELF_SHA256:
        raise BuildError(3, f'{byog.ELF_NAME} on this disc is not the version the port was made for: the image is patched or damaged. ' + NEEDED)
    source.iso = path
    if quick:
        return source
    digest, done = hashlib.sha256(), 0
    with open(path, 'rb') as f:
        while True:
            try:
                block = f.read(8 << 20)
            except OSError as e:
                raise BuildError(3, f'The disc image cannot be read to the end ({e.strerror}).', 'Make the image from your disc again.')
            if not block:
                break
            digest.update(block)
            done += len(block)
            OUT.progress(done, size, 'Checking the disc image')
    if digest.hexdigest() != byog.ISO_SHA256:
        source.warnings.append('The program on this disc is right, but the image is not the one the port was tested with. The game will be '
                               'built; if the image is damaged, it may fail later.')
    return source


# ---- the kit ----------------------------------------------------------------------------------
def file_sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(4 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def load_payload(root):
    """payload.json lists every installed file with its size and SHA-256 (written by build_installer.py)."""
    try:
        payload = json.loads((root / 'payload.json').read_text(encoding='utf-8'))
        assert isinstance(payload['files'], dict) and payload['kit_id']
        return payload
    except (OSError, ValueError, KeyError, AssertionError):
        raise BuildError(5, f'payload.json is missing or damaged in {root}.', 'Run the installer again; saves and settings are kept.')


def verify_payload(root, payload, prefix=''):
    bad, names = [], [n for n in payload['files'] if n.startswith(prefix)]
    for i, name in enumerate(names):
        size, sha = payload['files'][name]
        path = root / name
        if not path.is_file() or path.stat().st_size != size or file_sha256(path) != sha:
            bad.append(name)
        OUT.progress(i + 1, len(names), 'Checking the program files')
    if bad:
        raise BuildError(5, 'Program files are missing or damaged: ' + ', '.join(bad[:5]) + (' ...' if len(bad) > 5 else ''),
                         'A virus scanner may have removed them. Run the installer again; saves and settings are kept.')


def tool(kit, name):
    path = kit / name
    if not path.is_file():
        raise BuildError(5, f'A program file is missing: {path}', 'A virus scanner may have removed it. Run the installer again.')
    return path


# ---- setup.ini: the desktop shortcut and the renderers -------------------------------------------
# NSIS and the setup window read and write it too, hence UTF-16, which Windows' ini functions understand.
def read_ini(path):
    """{section: {key: value}}; {} when there is no such file."""
    found, section = {}, ''
    try:
        data = path.read_bytes()
    except OSError:
        return found
    if data[:2] in (b'\xff\xfe', b'\xfe\xff'):
        text = data.decode('utf-16', 'replace')
    else:
        text = data.decode('mbcs' if os.name == 'nt' else 'latin-1', 'replace')
    for line in text.splitlines():
        line = line.strip()
        if line[:1] == '[' and line[-1:] == ']':
            section = line[1:-1]
        elif '=' in line:
            key, value = line.split('=', 1)
            found.setdefault(section, {})[key.strip()] = value.strip()
    return found


def write_ini(path, section, values):
    """Replaces one section and keeps the others."""
    sections = {**read_ini(path), section: values}
    text = ''.join(f'[{name}]\r\n' + ''.join(f'{k}={v}\r\n' for k, v in lines.items()) for name, lines in sections.items() if name)
    temp = path.with_name('setup.ini.tmp')
    temp.write_bytes(text.encode('utf-16'))
    replace(temp, path)


# ---- the renderers ----------------------------------------------------------------------------
RENDERERS = ('vulkan', 'd3d11')  # ids, in the order of mok_renderers.h; build_installer.py compares them with the launcher's
RENDERER_WORDS = {'vulkan': 'vulkan', 'opengl': 'd3d11', 'd3d11': 'd3d11'}  # renderer= in pc_settings.ini
RUNNER, RUNNER_NOTE = 'ps2EntryRunner.exe', 'ps2EntryRunner.renderers'


def renderer_set(chosen):
    """The folder of that build in kit/runner."""
    return '+'.join(r for r in RENDERERS if r in chosen) or 'cpu'


class Renderers:
    """kit/runner has ps2EntryRunner.exe once for every set of renderers; one of them is copied to app/. mok_game.dll is the same
    for all of them. setup.ini: set=vulkan,d3d11 or cpu; first=the renderer a new settings file starts with."""

    def __init__(self, root):
        self.root, self.app, self.runners, self.ini = root, root / 'app', root / 'kit' / 'runner', root / 'setup.ini'

    @staticmethod
    def parse(text):
        names = [n for n in re.split(r'[,\s]+', text.lower()) if n]
        unknown = [n for n in names if n not in RENDERERS and n != 'cpu']
        if unknown or not names or ('cpu' in names and len(set(names)) > 1):
            raise BuildError(10, f'"{text}" is not a list of renderers.', f'Use {", ".join(RENDERERS)}, both with a comma, cpu, or auto.')
        return [r for r in RENDERERS if r in names]

    def stored(self):
        """The choice made before, or None."""
        text = read_ini(self.ini).get('renderers', {}).get('set', '')
        try:
            return self.parse(text) if text else None
        except BuildError:
            return None  # of a later version, or damaged

    def saved(self):
        """The renderer the player's settings name, or None."""
        try:
            text = (self.root / 'data' / 'pc_settings.ini').read_text(encoding='utf-8-sig', errors='replace')
        except OSError:
            return None
        found = re.search(r'^[ \t]*renderer[ \t]*=(.*)$', text, re.M)
        return RENDERER_WORDS.get(re.sub(r'\s', '', found.group(1)).lower()) if found else None

    def check_pc(self, answer):
        """What MokPcCheck.exe says; {} when it fails, which never stops anything."""
        if answer:
            return read_ini(answer)
        try:
            p = subprocess.run([str(self.app / 'MokPcCheck.exe'), '--format', 'ini'], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                               stderr=subprocess.DEVNULL, timeout=70, creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
        except (OSError, subprocess.SubprocessError):
            return {}
        found, section = {}, ''
        for line in p.stdout.decode('ascii', 'replace').splitlines() if p.returncode == 0 else ():
            if line[:1] == '[':
                section = line.strip()[1:-1]
            elif '=' in line:
                key, value = line.split('=', 1)
                found.setdefault(section, {})[key] = value
        return found

    def choose(self, wanted, answer=None):
        """(renderers, the first one). wanted: a list, 'auto', or None for the choice made before."""
        before = self.stored()
        chosen = self.parse(wanted) if wanted and wanted != 'auto' else before if not wanted else None
        if chosen is not None and len(chosen) < 2:
            first = chosen[0] if chosen else 'cpu'
            if wanted and chosen and answer:
                self.warn(self.check_pc(answer), chosen)
            return chosen, first
        pc = self.check_pc(answer)
        best = pc.get('pc', {}).get('recommended', '')
        if best not in (*RENDERERS, 'cpu'):
            best = ''
        if chosen is None:
            if best:
                OUT.emit('info', text=f'Renderer for this PC: {pc.get(best, {}).get("label", best)}. {pc["pc"].get("reason", "")} {pc["pc"].get("notes", "")}'.rstrip())
            else:
                OUT.emit('info', text='This PC could not be checked, so Direct3D 11 is used. The launcher can change it.')
            names = {best or 'd3d11'}
            saved = self.saved()
            # An install from before the choice had both, and its settings name one: that one stays as well.
            if not wanted and saved and (not best or pc.get(saved, {}).get('usable') == '1'):
                names.add(saved)
            chosen = [r for r in RENDERERS if r in names]
        else:
            self.warn(pc, chosen)
        return chosen, best if best in chosen else chosen[0] if chosen else 'cpu'

    @staticmethod
    def warn(pc, chosen):
        for r in chosen:
            if pc.get(r, {}).get('usable') == '0':
                OUT.emit('warning', text=f'{pc[r].get("label", r)} was chosen, but this PC cannot run it: {pc[r].get("reason", "")}')

    def fits(self, chosen):
        """Whether app/ has that build."""
        folder = self.runners / renderer_set(chosen)
        try:
            return all((self.app / n).stat().st_size == (folder / n).stat().st_size and file_sha256(self.app / n) == file_sha256(folder / n)
                       for n in (RUNNER, RUNNER_NOTE))
        except OSError:
            return False

    def place(self, chosen, first, payload):
        """Copies that build to app/ and stores the choice. The game must not be running (check_running)."""
        name = renderer_set(chosen)
        folder = self.runners / name
        if not (folder / RUNNER).is_file() or not (folder / RUNNER_NOTE).is_file():
            raise BuildError(5, f'A program file is missing: {folder / RUNNER}', 'Run the installer again; saves and settings are kept.')
        verify_payload(self.root, payload, f'kit/runner/{name}/')
        values = {'set': ','.join(chosen) or 'cpu', 'first': first}
        if not self.fits(chosen):
            self.app.mkdir(exist_ok=True)
            temps = [(self.app / (n + '.tmp'), self.app / n) for n in (RUNNER, RUNNER_NOTE)]
            try:
                for temp, target in temps:
                    shutil.copyfile(folder / target.name, temp)  # a new date, so the launcher knows that an older game log is about another build
                write_ini(self.ini, 'renderers', values)  # first: a build or repair finishes what stops here
                for temp, target in temps:
                    replace(temp, target, 5)
            except PermissionError:
                raise BuildError(7, f'{RUNNER} cannot be replaced: the game is still running.', 'Close the game and try again.')
            finally:
                for temp, _ in temps:
                    temp.unlink(missing_ok=True)
            OUT.emit('info', text=f'Renderers installed: {values["set"]}')
        elif read_ini(self.ini).get('renderers') != values:
            write_ini(self.ini, 'renderers', values)


# ---- running programs -------------------------------------------------------------------------
class Runner:
    """Runs the compiler and the recompiler quietly, at low priority; stop() ends whatever is running."""

    def __init__(self):
        self.lock, self.active, self.stopped = threading.Lock(), set(), False

    def run(self, command, cwd, what):
        flags = getattr(subprocess, 'CREATE_NO_WINDOW', 0) | getattr(subprocess, 'BELOW_NORMAL_PRIORITY_CLASS', 0)
        with self.lock:
            if self.stopped:
                raise BuildError(6, 'Stopped.')
            try:
                process = subprocess.Popen([str(c) for c in command], cwd=cwd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                           stderr=subprocess.STDOUT, creationflags=flags)
            except OSError as e:
                raise BuildError(5, f'{Path(str(command[0])).name} could not be started ({e.strerror}).',
                                 'A virus scanner may be blocking it. Run the installer again.')
            self.active.add(process)
        try:
            text = process.communicate()[0].decode('utf-8', 'replace')
        finally:
            with self.lock:
                self.active.discard(process)
        if process.returncode != 0:
            if self.stopped:
                raise BuildError(6, 'Stopped.')
            code = process.returncode & 0xFFFFFFFF
            OUT.emit('output', command=what, code=hex(code), text=text[-6000:])
            memory = 'out of memory' in text.lower() or 'bad_alloc' in text or code in (0xC0000017, 0xE06D7363)
            raise BuildError(6, f'{what} failed (code {hex(code)}).', 'The PC ran out of memory. Close other programs and try again.' if memory
                             else 'Try again: finished pieces are kept. If it fails at the same place, report it with the log file.')
        return text

    def stop(self):
        with self.lock:
            self.stopped = True
            for process in self.active:
                process.kill()


# ---- source files for the DLL -----------------------------------------------------------------
def write_if_changed(path, text):
    data = text.encode('utf-8')
    if not path.is_file() or path.read_bytes() != data:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)


def plan_game_units(generated):
    """[[file name, ...], ...]: small functions share a unit, large ones get their own."""
    units, small = [], []
    for p in sorted(generated.glob('*.cpp')):
        if p.stat().st_size >= BIG_SOURCE:
            units.append([p.name])
        else:
            small.append(p.name)
    return units + [small[i:i + UNITY] for i in range(0, len(small), UNITY)]


def write_table(new, src, elf_sha, kit_id):
    table = (new / 'table' / 'register_functions_full.cpp').read_text(encoding='utf-8')
    base = re.search(r'g_ps2RecompiledFunctionTableBase = (0x[0-9a-fA-F]+)u;', table)
    entries = re.findall(r'^\s*g_ps2RecompiledFunctionTable\[(\d+)\] = (\w+);', table, re.M)
    if not base or not entries:
        raise BuildError(6, 'The function table of the recompiler has an unexpected form.', 'Report this with the log file.')
    start = int(base.group(1), 16)
    write_if_changed(src / 'mok_table.cpp',
                     '#include "ps2_runtime.h"\n#include <ps2_recompiled_functions.h>\n#include <ps2_recompiled_stubs.h>\n'
                     f'extern const char kMokElfSha256[] = "{elf_sha}";\nextern const char kMokKitId[] = "{kit_id}";\n'
                     'extern const MokGameEntry kMokGameEntries[] = {\n'
                     + ''.join(f'{{0x{start + 4 * int(slot):x}u, {name}}},\n' for slot, name in entries)
                     + f'}};\nextern const uint32_t kMokGameEntryCount = {len(entries)}u;\n')
    return len(entries)


def write_forwards(new, src):
    """ps2_syscalls::X and ps2_stubs::X as the game code calls them: jumps through pointers the exe fills in."""
    used = set()
    for p in (new / 'generated').glob('*.cpp'):
        used.update(re.findall(r'\bps2_(syscalls|stubs)::(\w+)', p.read_text(encoding='utf-8')))
    named = ('stubs', 'TODO_NAMED') in used
    used = sorted(used - {('stubs', 'TODO_NAMED')})
    text = '#include "ps2_syscalls.h"\n#include "ps2_stubs.h"\n' + f'static MokGameFn s_f[{len(used) + 1}];\n'
    for i, (space, name) in enumerate(used):
        text += (f'namespace ps2_{space} {{ void {name}(uint8_t *m, R5900Context *c, PS2Runtime *r) {{ s_f[{i}](m, c, r); }} }}\n')
    if named:
        text += ('namespace ps2_stubs { void TODO_NAMED(const char *n, uint8_t *m, R5900Context *c, PS2Runtime *r) '
                 '{ g_mokHost->todoNamed(n, m, c, r); } }\n')
    text += 'static const char *const kNames[] = {' + ''.join(f'"{s}/{n}", ' for s, n in used) + 'nullptr};\n'
    text += ('bool mokResolveForwards(MokGameFn (*find)(const char *))\n{\n    for (uint32_t i = 0; kNames[i]; ++i)\n'
             '        if ((s_f[i] = find(kNames[i])) == nullptr)\n            return false;\n    return true;\n}\n')
    write_if_changed(src / 'mok_forwards.cpp', text)


def split_vu_blocks(folder, src):
    """The blocks are written as one class of about 1900 functions; several pieces compile in parallel."""
    count = 0
    if folder.is_dir():
        inc = (folder / 'ps2_vu1_blocks_generated.inc').read_text(encoding='utf-8')
        table = (folder / 'ps2_vu1_blocks_table.cpp').read_text(encoding='utf-8')
        rows = re.findall(r'^\s*(\{0x[0-9a-f]+u, \d+u, \d+u, \d+u, 0x[0-9a-f]+ull, 0x[0-9a-f]+ull\}),', table, re.M)
        body = re.search(r'^struct VuBlk\n\{\n    struct Ctx\n    \{\n.*?^    \};\n(.*?)^\};\n', inc, re.S | re.M)
        pieces = re.split(r'^(?=    // pc=0x)', body.group(1), flags=re.M) if body else []
        helpers, blocks = (pieces[0], pieces[1:]) if pieces else ('', [])
        names = [re.search(r'\bint32_t b(\d+)\(', b) for b in blocks]
        if not rows or len(rows) != len(blocks) or any(m is None or int(m.group(1)) != i for i, m in enumerate(names)):
            raise BuildError(6, 'The VU1 blocks have an unexpected form.', 'Report this with the log file.')
        count = len(blocks)
        parts = [[] for _ in range(VU_PARTS)]
        weight = [0] * VU_PARTS
        for i in sorted(range(count), key=lambda i: -len(blocks[i])):
            k = weight.index(min(weight))
            parts[k].append(i)
            weight[k] += len(blocks[i])
        for k, ids in enumerate(parts):
            write_if_changed(src / f'mok_vu_{k:02}.cpp',
                             '#include "mok_vu_block.h"\nnamespace\n{\nstruct VuBlk : VU1Interpreter\n{\n    using Ctx = MokVuCtx;\n' + helpers
                             + ''.join(blocks[i] for i in sorted(ids)) + '};\n}\n'
                             + ''.join(f'int32_t mokVuB{i}(VU1Interpreter &V, const MokVuCtx &C) {{ return VuBlk::b{i}(V, C); }}\n' for i in sorted(ids)))
    text = '#include "mok_vu_block.h"\nconst MokVuHost *g_mokVu = nullptr;\nextern const uint32_t kMokVuBlockCount = ' + f'{count}u;\n'
    signature = 'int32_t mokRunVuBlock(VU1Interpreter *V, uint32_t id, uint8_t *data, uint32_t size, GS *gs, PS2Memory *memory, uint64_t budgetEnd, const uint8_t *valid, const MokVuHost *host)\n{\n'
    if count:
        text += ''.join(f'int32_t mokVuB{i}(VU1Interpreter &, const MokVuCtx &);\n' for i in range(count))
        text += 'static const MokVuFn kRun[] = {' + ', '.join(f'mokVuB{i}' for i in range(count)) + '};\n'
        text += 'static const ps2vu1blocks::CompiledBlock kRows[] = {\n' + ',\n'.join(rows) + '};\n'
        text += 'extern const ps2vu1blocks::CompiledBlock *const kMokVuBlocks = kRows;\n' + signature
        text += ('    g_mokVu = host;\n    const MokVuCtx ctx{data, size, gs, memory, budgetEnd, valid};\n    int32_t next = static_cast<int32_t>(id);\n'
                 '    while (next >= 0 && static_cast<uint32_t>(next) < kMokVuBlockCount)\n        next = kRun[next](*V, ctx);\n    return next;\n}\n')
    else:
        text += 'extern const ps2vu1blocks::CompiledBlock *const kMokVuBlocks = nullptr;\n' + signature + '    return -1;\n}\n'
    write_if_changed(src / 'mok_vu_table.cpp', text)
    return count


# ---- the desktop shortcut ---------------------------------------------------------------------
class GUID(ctypes.Structure):
    _fields_ = [('a', ctypes.c_uint32), ('b', ctypes.c_uint16), ('c', ctypes.c_uint16), ('d', ctypes.c_ubyte * 8)]

    def __init__(self, text):
        super().__init__()
        ctypes.oledll.ole32.CLSIDFromString('{' + text + '}', ctypes.byref(self))


class ShellLink:
    """A .lnk file through Windows' own IShellLinkW and IPersistFile."""

    def __enter__(self):
        ole = ctypes.OleDLL('ole32')
        ctypes.WinDLL('ole32').CoInitializeEx(None, 2)
        self.link, self.file = ctypes.c_void_p(), ctypes.c_void_p()
        ole.CoCreateInstance(ctypes.byref(GUID('00021401-0000-0000-C000-000000000046')), None, 1,
                             ctypes.byref(GUID('000214F9-0000-0000-C000-000000000046')), ctypes.byref(self.link))
        self.call(self.link, 0, ctypes.byref(GUID('0000010B-0000-0000-C000-000000000046')), ctypes.byref(self.file))
        return self

    def __exit__(self, *_):
        for pointer in (self.file, self.link):
            if pointer:
                self.call(pointer, 2)

    @staticmethod
    def call(pointer, index, *args):
        """Calls a method by its place in the interface; a failure is an OSError."""
        table = ctypes.cast(pointer, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p))).contents
        result = ctypes.WINFUNCTYPE(ctypes.c_long, ctypes.c_void_p, *(type(a) if isinstance(a, ctypes._SimpleCData) else ctypes.c_void_p for a in args))
        code = result(table[index])(pointer, *args)
        if code < 0:
            raise ctypes.WinError(code)

    def save(self, path, target, folder, icon, description):
        text = ctypes.c_wchar_p
        self.call(self.link, 20, text(str(target)))
        self.call(self.link, 9, text(str(folder)))
        self.call(self.link, 17, text(str(icon)), ctypes.c_int(0))
        self.call(self.link, 7, text(description))
        self.call(self.file, 6, text(str(path)), ctypes.c_int(1))

    def target(self, path):
        self.call(self.file, 5, ctypes.c_wchar_p(str(path)), ctypes.c_uint32(0))
        buffer = ctypes.create_unicode_buffer(32768)
        self.call(self.link, 3, buffer, ctypes.c_int(len(buffer)), None, ctypes.c_uint32(4))  # SLGP_RAWPATH
        return Path(buffer.value)

    def icon(self):
        """Where the icon of the link read by target() is."""
        buffer, number = ctypes.create_unicode_buffer(32768), ctypes.c_int()
        self.call(self.link, 16, buffer, ctypes.c_int(len(buffer)), ctypes.byref(number))
        return Path(buffer.value), number.value


def desktop_folder():
    test = os.environ.get('MOK_TEST_DESKTOP')  # used only by the tests
    if test:
        return Path(test)
    found = ctypes.c_wchar_p()
    ctypes.oledll.shell32.SHGetKnownFolderPath(ctypes.byref(GUID('B4BFCC3A-DB2C-424C-B029-7FE99A87C641')), 0, None, ctypes.byref(found))
    folder = Path(found.value)
    ctypes.windll.ole32.CoTaskMemFree(found)
    return folder


class Shortcut:
    """The choice and the shortcut. setup.ini has state=wanted (make it after the next good build), made (never again by
    itself, so one that the owner deleted stays deleted) or no, and path=the shortcut made."""

    def __init__(self, root):
        self.ini, self.launcher, self.icon = root / 'setup.ini', root / 'app' / 'MarkOfKriLauncher.exe', root / 'MarkOfKri.ico'
        self.look = root / 'data' / 'original' / 'look'
        values = read_ini(self.ini).get('desktop_shortcut', {})
        self.state, self.path = values.get('state', 'no'), values.get('path', '')

    def store(self, state, path=''):
        self.state, self.path = state, str(path)
        write_ini(self.ini, 'desktop_shortcut', {'state': state, 'path': path})

    def choose(self, answer):
        if answer == 'yes':
            self.store('wanted', self.path)
        elif answer == 'no' and self.state != 'made':
            self.store('no')

    def is_ours(self, path):
        with ShellLink() as link:
            target = link.target(path)
        return os.path.normcase(target) == os.path.normcase(self.launcher), target

    def game_icon(self, iso):
        """The icon that the launcher draws from the art on the player's disc image; ours if it cannot."""
        icon = self.look / 'MarkOfKri_emblem.ico'
        if iso:
            try:
                subprocess.run([str(self.launcher), '--make-icon', str(iso), str(icon)], timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
            except (OSError, subprocess.SubprocessError):
                pass
        return icon if icon.is_file() else self.icon

    def make(self, iso=None):
        """After a good build. A problem here is only a warning: the game is ready all the same."""
        if self.state == 'made':
            self.refresh_icon(iso)
        if self.state != 'wanted':
            return
        try:
            folder = desktop_folder()
            for n in range(1, 10):
                path = folder / ('Mark of Kri.lnk' if n == 1 else f'Mark of Kri ({n}).lnk')
                if not path.exists():
                    break
                ours, target = self.is_ours(path)
                if ours:
                    self.store('made', path)
                    return
                if target.name.lower() == self.launcher.name.lower() and not target.exists():
                    break  # left by an install that is gone
            else:
                raise OSError('too many shortcuts of that name')
            # The launcher, not the game: it knows the disc image, prepares the shaders and needs no console window.
            with ShellLink() as link:
                link.save(path, self.launcher, self.launcher.parent, self.game_icon(iso), 'The Mark of Kri (PC port)')
            self.store('made', path)
            OUT.emit('info', text=f'Desktop shortcut made: {path}')
        except OSError as e:
            OUT.emit('warning', text=f'The desktop shortcut could not be made ({e.strerror or e}). The Start menu has one.')

    def refresh_icon(self, iso):
        """Gives a shortcut with an icon of ours from an older version the present one. One that is gone, leads elsewhere or has
        an icon of the owner's own choice stays as it is."""
        path = Path(self.path) if self.path else None
        try:
            if not path or not path.is_file() or not self.is_ours(path)[0]:
                return
            with ShellLink() as link:
                link.target(path)
                now = os.path.normcase(link.icon()[0])
                if now not in (os.path.normcase(self.icon), os.path.normcase(self.look / 'MarkOfKri.ico')):
                    return
                new = self.game_icon(iso)
                if now == os.path.normcase(new):
                    return
                link.call(link.link, 17, ctypes.c_wchar_p(str(new)), ctypes.c_int(0))
                link.call(link.file, 6, ctypes.c_wchar_p(str(path)), ctypes.c_int(1))
            ctypes.windll.shell32.SHChangeNotify(0x2000, 0x1005, ctypes.c_wchar_p(str(path)), None)  # update item, by path, at once
        except OSError:
            pass  # only the picture

    def remove(self):
        path = Path(self.path) if self.path else None
        if path and path.suffix.lower() == '.lnk' and path.is_file() and self.is_ours(path)[0]:
            path.unlink()


# ---- the build --------------------------------------------------------------------------------
class Builder:
    def __init__(self, root, args):
        self.root, self.args = root, args
        self.app, self.kit, self.data, self.work = root / 'app', root / 'kit', root / 'data', root / 'work'
        self.dll = self.app / 'mok_game.dll'
        self.runner = Runner()

    def state(self):
        try:
            return json.loads((self.app / 'mok_game.json').read_text(encoding='utf-8'))
        except (OSError, ValueError):
            return {}

    def key(self, payload, byog):
        text = json.dumps([payload['kit_id'], byog.ELF_SHA256, not self.args.no_vu1])
        return hashlib.sha256(text.encode()).hexdigest()

    def up_to_date(self, key):
        state = self.state()
        return (state.get('key') == key and self.dll.is_file() and self.dll.stat().st_size == state.get('size')
                and file_sha256(self.dll) == state.get('sha256'))

    def check_running(self):
        """An exe that is running cannot be opened for writing."""
        for path in (self.app / RUNNER, self.dll):
            if path.is_file():
                try:
                    with open(path, 'r+b'):
                        pass
                except PermissionError:
                    raise BuildError(7, f'{path.name} is in use: the game is still running, or the folder is read-only.',
                                     'Close the game and try again.')

    def check_space(self):
        folder = self.root
        while not folder.exists():
            folder = folder.parent
        free = shutil.disk_usage(folder).free
        used = sum(p.stat().st_size for p in self.work.rglob('*') if p.is_file()) if self.work.is_dir() else 0
        need = max(WORK_BYTES - used, 200 << 20)
        if free < need:
            raise BuildError(4, f'Not enough disk space on {folder.anchor}: {need >> 20} MB are needed while building, {free >> 20} MB are free.',
                             'Free some space and try again. Finished pieces are kept.')
        return free, need

    def jobs(self):
        wanted = self.args.jobs or int(os.environ.get('MOK_TEST_JOBS') or 0)  # the variable: for the tests of the setup window
        if wanted:
            return max(1, wanted)
        cores = max(1, usable_processors() - 1)
        return max(1, min(cores, max(1, free_memory() // JOB_BYTES)))

    def put_executable(self, byog, elf):
        """data/original/SCUS_971.40. The memory cards live beside it (mc0, mc0.formatted, ...): nothing else there is touched."""
        folder = self.data / 'original'
        folder.mkdir(parents=True, exist_ok=True)
        target = folder / byog.ELF_NAME
        if target.is_file():
            if target.read_bytes() == elf:
                return
            replace(target, target.with_name(target.name + '.bak'))
        temp = target.with_name(target.name + '.tmp')
        temp.write_bytes(elf)
        replace(temp, target)

    def write_launcher_ini(self, iso):
        """Kept when it exists; only a missing disc image is filled in."""
        ini = self.app / 'launcher.ini'
        if not ini.is_file():
            text = '# Mark of Kri launcher settings\nrunner_exe=ps2EntryRunner.exe\ngame_dir=../data\n' + f'iso_path={iso or ""}\n'
        else:
            text = ini.read_text(encoding='utf-8-sig')
            found = re.search(r'^iso_path=(.*)$', text, re.M)
            if iso is None or (found and found.group(1).strip() and Path(found.group(1).strip()).is_file()):
                return
            line = f'iso_path={iso}'
            text = text[:found.start()] + line + text[found.end():] if found else text.rstrip('\n') + '\n' + line + '\n'
        temp = ini.with_name('launcher.ini.tmp')
        temp.write_text(text, encoding='utf-8')
        replace(temp, ini)

    def generate(self, byog, elf, key):
        """work/new: the C++ files. Kept until the build is finished."""
        done = self.work / 'generated.ok'
        if done.is_file() and done.read_text() == key:
            OUT.emit('info', text='Using the code already generated')
            return self.work / 'new'
        for _ in range(20):
            shutil.rmtree(self.work, ignore_errors=True)
            if not self.work.exists():
                break
            time.sleep(0.5)  # see replace()
        else:
            raise BuildError(8, f'{self.work} cannot be emptied: a program is using it.', 'Restart the PC and try again.')
        self.work.mkdir(parents=True)
        elf_file = self.work / byog.ELF_NAME
        elf_file.write_bytes(elf)
        byog.WORK = self.work / 'recomp'
        byog.run = lambda command, log=None, cwd=None: log.write_text(self.runner.run(command, cwd, Path(str(command[0])).name), encoding='utf-8')
        try:
            new, functions, entries = byog.generate(elf_file, tool(self.kit, 'bin/ps2_recomp.exe').parent, not self.args.no_vu1)
        except byog.Error as e:
            raise BuildError(6, f'Recompiling the game failed: {e}', 'Report this with the log file.')
        replace(new, self.work / 'new')
        OUT.emit('info', text=f'{functions} functions, {entries} entry points')
        done.write_text(key)
        return self.work / 'new'

    def write_sources(self, new, elf_sha, kit_id):
        src = self.work / 'src'
        units = plan_game_units(new / 'generated')
        for i, names in enumerate(units):
            write_if_changed(src / f'game_{i:03}.cpp', ''.join(f'#include "../new/generated/{n}"\n' for n in names))
        write_table(new, src, elf_sha, kit_id)
        write_forwards(new, src)
        blocks = split_vu_blocks(new / 'vu1', src)
        OUT.emit('info', text=f'{len(units)} pieces of game code, {blocks} VU1 blocks')
        shutil.copyfile(self.kit / 'module' / 'mok_module.cpp', src / 'mok_module.cpp')

        def cost(path):
            m = re.match(r'game_(\d+)', path.name)
            return sum((new / 'generated' / n).stat().st_size for n in units[int(m.group(1))]) if m else path.stat().st_size * 2
        return sorted(((cost(p), p) for p in src.glob('*.cpp')), key=lambda t: (-t[0], t[1].name))

    def compile(self, sources):
        clang = tool(self.kit, 'llvm/bin/clang.exe')
        obj = self.work / 'obj'
        obj.mkdir(exist_ok=True)
        # Relative paths: the folder name never reaches the DLL, and any character in it works.
        include = lambda p: os.path.relpath(p, self.work)
        common = [clang, '-c', *TARGET_FLAGS, '-I', include(self.kit / 'include'), '-I', include(self.kit / 'module'), '-I', 'new/include']
        todo = [(cost, p) for cost, p in sources if not (obj / (p.stem + '.obj')).is_file()]
        total, finished = sum(c for c, _ in sources), sum(c for c, _ in sources) - sum(c for c, _ in todo)
        jobs = self.jobs()
        OUT.emit('info', text=f'{len(todo)} of {len(sources)} pieces to compile, {jobs} at a time')

        def one(path):
            name = path.stem
            flags = VU_FLAGS if name.startswith('mok_vu_') else []
            self.runner.run([*common, *flags, f'src/{path.name}', '-o', f'obj/{name}.tmp'], self.work, f'Compiling {path.name}')
            replace(obj / f'{name}.tmp', obj / f'{name}.obj')  # an .obj is always complete

        OUT.progress(finished, total, 'Compiling')
        with concurrent.futures.ThreadPoolExecutor(jobs) as pool:
            running = {pool.submit(one, p): c for c, p in todo}
            try:
                for f in concurrent.futures.as_completed(running):
                    f.result()
                    finished += running[f]
                    OUT.progress(finished, total, 'Compiling')
            except BaseException:
                for f in running:
                    f.cancel()
                self.runner.stop()
                raise

    def link(self, sources):
        response = ['/dll', '/noentry', '/nodefaultlib', '/machine:x64', '/out:mok_game.dll', '/opt:ref', '/opt:icf', '/dynamicbase',
                    '/highentropyva', '/nxcompat', '/Brepro', '/lldignoreenv'] + [f'obj/{p.stem}.obj' for _, p in sources]
        (self.work / 'link.rsp').write_text('\n'.join(response), encoding='utf-8')
        self.runner.run([tool(self.kit, 'llvm/bin/lld-link.exe'), '@link.rsp'], self.work, 'Linking')
        built = self.work / 'mok_game.dll'
        try:
            library = ctypes.WinDLL(str(built))
            library.mokGameModule.restype = ctypes.c_void_p
            refused = library.mokGameModule(None) is None
            ctypes.windll.kernel32.FreeLibrary(ctypes.c_void_p(library._handle))
        except (OSError, AttributeError) as e:
            raise BuildError(6, f'The finished mok_game.dll does not load ({e}).', 'A virus scanner may be blocking it.')
        if not refused:
            raise BuildError(6, 'The finished mok_game.dll does not answer as expected.', 'Report this with the log file.')
        return built

    def install(self, built, key):
        state = {'key': key, 'size': built.stat().st_size, 'sha256': file_sha256(built), 'built': time.strftime('%Y-%m-%d %H:%M')}
        self.app.mkdir(exist_ok=True)
        try:
            shutil.copyfile(built, self.app / 'mok_game.dll.tmp')
            replace(self.app / 'mok_game.dll.tmp', self.dll, 5)
        except PermissionError:
            raise BuildError(7, 'mok_game.dll cannot be replaced: the game is still running.', 'Close the game and try again.')
        (self.app / 'mok_game.json').write_text(json.dumps(state, indent=2), encoding='utf-8')

    def build(self):
        byog = load_byog(self.kit)
        steps = ['Checking the program files', 'Checking your copy of the game', 'Recompiling the game code', 'Compiling (the long part)',
                 'Linking', 'Finishing']

        def step(n):
            OUT.emit('step', n=n, of=len(steps), text=steps[n - 1])

        step(1)
        payload = load_payload(self.root)
        verify_payload(self.root, payload, 'kit/')
        self.check_running()
        renderers = Renderers(self.root)
        if not self.args.dry_run and not ((stored := renderers.stored()) is not None and renderers.fits(stored)):
            renderers.place(*renderers.choose(None), payload)
        free, need = self.check_space()
        step(2)
        source = read_source(byog, Path(self.args.source).absolute(), self.args.quick)
        for text in source.warnings:
            OUT.emit('warning', text=text)
        key = self.key(payload, byog)
        current = self.up_to_date(key)
        if self.args.dry_run:
            for text in (f'install folder: {self.root}', f'disc image: {source.iso or "none yet"}', f'disk: {need >> 20} MB needed, {free >> 20} MB free',
                         f'compiler processes: {self.jobs()}', f'renderers: {"after a check of this PC" if (stored := renderers.stored()) is None else ", ".join(stored) or "cpu"}',
                         'the game is already built and up to date' if current else 'the game will be built'):
                OUT.emit('plan', text=text)
            return source
        self.put_executable(byog, source.elf)
        self.write_launcher_ini(source.iso)
        if current:
            OUT.emit('info', text='The game is already built and up to date')
            return source
        with keep_awake():
            step(3)
            new = self.generate(byog, source.elf, key)
            sources = self.write_sources(new, byog.ELF_SHA256, payload['kit_id'])
            step(4)
            self.compile(sources)
            step(5)
            built = self.link(sources)
            step(6)
            self.install(built, key)
        if not self.args.keep_work:
            shutil.rmtree(self.work, ignore_errors=True)
        return source


def usable_processors():
    """Those this process may use: Task Manager or a tool may have limited it, which Python does not see on Windows."""
    try:
        kernel, mask, system = ctypes.WinDLL('kernel32'), ctypes.c_size_t(), ctypes.c_size_t()
        kernel.GetProcessAffinityMask(ctypes.c_void_p(-1), ctypes.byref(mask), ctypes.byref(system))
        if mask.value and mask.value != system.value:
            return mask.value.bit_count()
    except AttributeError:
        pass
    return os.cpu_count() or 2


def free_memory():
    class Status(ctypes.Structure):
        _fields_ = [('length', ctypes.c_uint32), ('load', ctypes.c_uint32)] + [(n, ctypes.c_uint64) for n in
                    ('total', 'available', 'page_total', 'page_available', 'virtual', 'virtual_available', 'extended')]
    status = Status(length=ctypes.sizeof(Status))
    try:
        ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status))
        return status.available
    except AttributeError:
        return 4 << 30


class keep_awake:
    """Asks Windows not to go to sleep while this process builds. Ends with the process; no setting is changed."""

    def __enter__(self):
        self.set(0x80000001)  # ES_CONTINUOUS | ES_SYSTEM_REQUIRED

    def __exit__(self, *_):
        self.set(0x80000000)

    @staticmethod
    def set(flags):
        try:
            ctypes.windll.kernel32.SetThreadExecutionState(ctypes.c_uint32(flags))
        except AttributeError:
            pass


class single_build:
    """One build per install folder. The lock file is freed by Windows when the process ends, however it ends."""

    def __init__(self, root):
        self.path = root / 'build.lock'

    def __enter__(self):
        import msvcrt
        self.file = open(self.path, 'a+b')
        try:
            self.file.seek(0)
            msvcrt.locking(self.file.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError:
            self.file.close()
            raise BuildError(9, 'Another build is already running.', 'Wait until it is finished.')

    def __exit__(self, *_):
        self.file.close()
        try:
            self.path.unlink()
        except OSError:
            pass


def main(argv=None):
    global OUT
    for stream in (sys.stdout, sys.stderr):  # a folder name must not break the output on a console with another code page
        if hasattr(stream, 'reconfigure'):
            stream.reconfigure(errors='replace')
    parser = argparse.ArgumentParser(description='Builds the Mark of Kri game code from your own copy.')
    parser.add_argument('command', choices=['check', 'build', 'renderer', 'status', 'verify', 'clean', 'unshortcut'])
    parser.add_argument('--source', help='your .iso disc image, or SCUS_971.40 from it')
    parser.add_argument('--root', type=Path, default=Path(__file__).resolve().parents[1], help='install folder')
    parser.add_argument('--jobs', type=int, default=0)
    parser.add_argument('--shortcut', choices=['yes', 'no'])
    parser.add_argument('--set', help='renderer: vulkan, d3d11, both with a comma, cpu or auto')
    parser.add_argument('--check', type=Path, help='renderer: the answer of MokPcCheck.exe --format ini, if it ran already')
    for name in ('json', 'dry-run', 'no-vu1', 'keep-work', 'quick'):
        parser.add_argument('--' + name, action='store_true')
    args = parser.parse_args(argv)
    if args.command in ('check', 'build') and not args.source:
        parser.error('--source is needed')
    OUT = Output(args.json)
    root = args.root.absolute()
    builder, log = Builder(root, args), ''
    try:
        if args.command == 'check':
            source = read_source(load_byog(builder.kit), Path(args.source).absolute(), args.quick)
            for text in source.warnings:
                OUT.emit('warning', text=text)
            OUT.emit('done', playable=source.iso is not None)
            if not args.json:
                print('This copy can be used' + ('' if source.iso else ' to build, but not to play'))
        elif args.command == 'verify':
            verify_payload(root, load_payload(root))
            if (stored := Renderers(root).stored()) is None or not Renderers(root).fits(stored):
                raise BuildError(5, f'app/{RUNNER} is missing or not the one that was chosen.', 'Run "Build or repair the game" or the installer again.')
            OUT.emit('done')
            if not args.json:
                print('All program files are intact')
        elif args.command == 'status':
            current = builder.up_to_date(builder.key(load_payload(root), load_byog(builder.kit)))
            OUT.emit('done', built=current, renderers=Renderers(root).stored())
            if not args.json:
                print('built' if current else 'not built, or built for another version')
        elif args.command == 'renderer':
            if not root.is_dir():
                raise BuildError(5, f'The install folder does not exist: {root}')
            renderers = Renderers(root)
            with single_build(root):
                chosen, first = renderers.choose(args.set, args.check)
                builder.check_running()
                renderers.place(chosen, first, load_payload(root))
            OUT.emit('done', renderers=chosen, first=first)
            if not args.json:
                print('Renderers: ' + (', '.join(chosen) or 'cpu'))
        elif args.command == 'unshortcut':
            Shortcut(root).remove()
            OUT.emit('done')
        elif args.command == 'clean':
            shutil.rmtree(builder.work, ignore_errors=True)
            OUT.emit('done')
        elif args.dry_run:
            source = builder.build()
            OUT.emit('done', playable=source.iso is not None)
        else:
            if not root.is_dir():
                raise BuildError(5, f'The install folder does not exist: {root}')
            log = OUT.open_log(root / 'logs')
            OUT.emit('log', path=log)
            with single_build(root):
                shortcut = Shortcut(root)
                shortcut.choose(args.shortcut)
                source = builder.build()
                shortcut.make(source.iso)
            OUT.emit('done', playable=source.iso is not None)
        OUT.close()
        return 0
    except BuildError as e:
        code, message, hint = e.code, e.message, e.hint
    except KeyboardInterrupt:
        builder.runner.stop()
        code, message, hint = 6, 'Stopped.', 'Start it again to go on.'
    except PermissionError as e:
        code, message, hint = 8, f'No permission to write {e.filename}.', 'Choose another install folder, or check the virus scanner (Controlled folder access).'
    except OSError as e:
        full = getattr(e, 'winerror', None) == 112 or e.errno == 28
        code, message, hint = (4, 'The disk is full.', 'Free some space and try again.') if full else (8, f'{e.strerror}: {e.filename}', '')
    except Exception as e:  # a fault in the scripts: the log gets the details
        OUT.emit('output', text=traceback.format_exc())
        code, message, hint = 6, f'Unexpected problem: {type(e).__name__}: {e}', 'Report this with the log file.'
    OUT.emit('error', code=code, text=message, hint=hint, log=log)
    if not args.json:
        print(f'ERROR: {message}\n{hint}'.rstrip(), file=sys.stderr)
    OUT.close()
    return code


if __name__ == '__main__':
    sys.exit(main())
