#!/usr/bin/env python3
"""Puts the installer together (see README.md).

usage: python build_installer.py --config <paths.json> [--repo <clean copy>] [--check | --stage-only] [--out dist]

  --check        say what is missing and which files would go in; writes nothing
  --stage-only   make and scan the payload folder, but do not run NSIS

paths.json names files made or downloaded before (this script downloads and compiles nothing); see paths.example.json.
Every downloaded archive is checked against its SHA-256 in downloads.json. The payload is made only from the lists below,
and the run stops if anything in it looks like a file of the game or code made from it.
"""
import argparse
import getpass
import hashlib
import itertools
import json
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE / 'gamekit'), str(HERE / 'art'), str(HERE / 'engine')]
sys.dont_write_bytecode = True
import make_art
import make_kit
import mokbuild
import publish_check

# paths.json key -> what it is
INPUTS = {
    'runner_dir': 'folder with one folder for every set of renderers (cpu, d3d11, vulkan, vulkan+d3d11), each with the ps2EntryRunner.exe of a '
                  'build with -DMOK_GAME_MODULE=ON and those MOK_RENDERERS, ps2EntryRunner.renderers and its DLLs',
    'launcher': 'MarkOfKriLauncher.exe, with MokPcCheck.exe beside it',
    'setup': 'MokSetup.exe (setup/build_setup.cmd)',
    'tools_dir': 'folder with ps2_analyzer.exe and ps2_recomp.exe (below it, at any depth)',
    'llvm_archive': 'the LLVM archive named in downloads.json',
    'python_archive': 'the Python archive named in downloads.json',
    'crt_dir': 'Microsoft.VC*.CRT folder of the Visual Studio redistributables (x64)',
}
RUNNER_DLLS = re.compile(r'(avcodec|avformat|avutil|swresample|swscale)-\d+\.dll', re.I)
SYSTEM_DLLS = re.compile(r'(api-ms-win-.*|ext-ms-.*|kernel32|user32|gdi32|advapi32|shell32|shcore|ole32|oleaut32|ws2_32|winmm|bcrypt|crypt32|'
                         r'secur32|ncrypt|ntdll|opengl32|d3d9|d3d11|d3d12|dxgi|dxva2|d3dcompiler_47|xinput1_4|xinput9_1_0|setupapi|cfgmgr32|imm32|'
                         r'version|comdlg32|comctl32|dwmapi|uxtheme|hid|avrt|mfplat|mf|mfreadwrite|psapi|iphlpapi|shlwapi|dbghelp|userenv|'
                         r'ucrtbase|usp10|dwrite|d2d1|avicap32|msvcrt|rpcrt4|windowscodecs|dsound|powrprof)\.dll', re.I)
CRT_DLLS = ['msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll']
LLVM_FILES = re.compile(r'[^/]+/(bin/(clang|lld-link)\.exe|lib/clang/\d+/include/[^/]+\.(h|inc|def))')

GAME_NAMES = re.compile(r'(SC[A-Z]{2}_\d{3}\.\d{2}.*|SYSTEM\.CNF|.*\.(iso|bin|cue|chd|cso|elf|irx|pss|vag|ps2|psu|max|sav)|mok_game\..*|'
                        r'mc\d.*|register_functions.*|ps2_recompiled_.*|.*_0x[0-9a-f]{6}\.cpp|launcher\.ini|pc_settings\.ini|.*\.pdb|.*\.log)', re.I)
GAME_TEXT = [(re.compile(rb'\A\x7fELF'), 'a PlayStation program'), (re.compile(rb'ctx->pc = 0x[0-9a-f]{6}u;'), 'recompiled game code'),
             (re.compile(rb'^struct VuBlk\s*$', re.M), 'VU1 blocks'), (re.compile(rb'g_ps2RecompiledFunctionTable\[\d+\] = '), 'game function table')]
SCRIPTS = {'byog.py', 'vu1_blockgen.py', 'vu1_static_blocks.py', 'mokbuild.py'}  # hold these patterns to search or write them


class PackageError(Exception):
    pass


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(4 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def scan(folder, private=()):
    """[(path, reason)] for files that look like the game or are made from it, or that hold one of the words in `private`."""
    found = []
    words = [(w, w.encode(code)) for w in private if w for code in ('utf-8', 'utf-16-le')]
    for path in sorted(p for p in Path(folder).rglob('*') if p.is_file()):
        reason = 'name' if GAME_NAMES.fullmatch(path.name) else None
        if not reason and path.name not in SCRIPTS:
            data = path.read_bytes()
            reason = next((why for pattern, why in GAME_TEXT if pattern.search(data)), None)
            reason = reason or next((f'names this PC or its user ({w})' for w, raw in words if raw in data), None)
        if reason:
            found.append((str(path), reason))
    return found


def game_art(folder, repo):
    """[(path, reason)] for icons and pictures that are not our own, whatever their names: some are made from the player's disc."""
    return [(str(Path(folder) / name), why) for name, why in publish_check.find(folder, [repo / 'launcher' / 'assets'])]


def imports(path):
    """DLL names in the import and delay-import tables of a 64-bit PE file."""
    data = path.read_bytes()
    pe = int.from_bytes(data[0x3c:0x40], 'little')
    if data[:2] != b'MZ' or data[pe:pe + 4] != b'PE\0\0' or data[pe + 24:pe + 26] != b'\x0b\x02':
        raise PackageError(f'{path} is not a 64-bit Windows program')
    word = lambda at, n=4: int.from_bytes(data[at:at + n], 'little')
    table = pe + 24 + word(pe + 20, 2)
    sections = [(word(s + 12), max(word(s + 8), word(s + 16)), word(s + 20)) for s in (table + 40 * i for i in range(word(pe + 6, 2)))]

    def at(rva):
        return next((rva - start + raw for start, size, raw in sections if start <= rva < start + size), None)
    names = set()
    for entry, step, field in ((1, 20, 12), (13, 32, 4)):
        position = at(word(pe + 24 + 112 + 8 * entry))
        while position and word(position + field):
            name = at(word(position + field))
            names.add(data[name:data.index(b'\0', name)].decode('ascii').lower())
            position += step
    return names


def runner_dlls(folder, crt):
    """The DLLs ps2EntryRunner.exe needs, and theirs, from its folder. Nothing else that lies there is taken."""
    here = {p.name.lower(): p for p in folder.glob('*.dll')}
    todo, wanted, missing = [folder / 'ps2EntryRunner.exe'], {}, set()
    todo += [p for n, p in here.items() if RUNNER_DLLS.fullmatch(n)]
    wanted.update({p.name.lower(): p for p in todo[1:]})
    while todo:
        for name in imports(todo.pop()):
            if name in wanted or name in crt or SYSTEM_DLLS.fullmatch(name):
                continue
            if name in here:
                wanted[name] = here[name]
                todo.append(here[name])
            else:
                missing.add(name)
    if missing:
        raise PackageError('DLLs needed by ps2EntryRunner.exe were not found: ' + ', '.join(sorted(missing)))
    return sorted(wanted.values())


def runner_sets():
    """Every set of renderers a player can choose; the names of the folders in runner_dir and kit/runner."""
    return [mokbuild.renderer_set(c) for n in range(len(mokbuild.RENDERERS) + 1) for c in itertools.combinations(mokbuild.RENDERERS, n)]


def check_runners(folder):
    """The builds in runner_dir: [folder]. Each says itself which renderers it has."""
    found = []
    for name in runner_sets():
        note = folder / name / mokbuild.RUNNER_NOTE
        if not (folder / name / mokbuild.RUNNER).is_file() or not note.is_file():
            raise PackageError(f'{folder / name}: {mokbuild.RUNNER} or {mokbuild.RUNNER_NOTE} is missing; build it with MOK_RENDERERS={"cpu" if name == "cpu" else name.replace("+", ";")}')
        if (has := mokbuild.renderer_set(mokbuild.Renderers.parse(note.read_text(encoding='ascii')))) != name:
            raise PackageError(f'{folder / name} was built with other renderers: {has}')
        found.append(folder / name)
    return found


def check_inputs(paths, downloads):
    problems = []
    for key, what in INPUTS.items():
        path = Path(paths.get(key) or 'missing')
        if not paths.get(key) or not path.exists():
            problems.append(f'{key}: not found ({what})')
        elif key in downloads:
            expected = downloads[key]['sha256']
            if not expected:
                problems.append(f'{key}: downloads.json has no SHA-256 yet; take it from {downloads[key]["sha256_source"]}')
            elif sha256(path) != expected:
                problems.append(f'{key}: SHA-256 differs from downloads.json; download it again from {downloads[key]["url"]}')
    if paths.get('launcher') and not Path(paths['launcher']).with_name('MokPcCheck.exe').is_file():
        problems.append('MokPcCheck.exe is not beside the launcher')
    if Path(paths.get('runner_dir') or 'missing').is_dir():
        try:
            check_runners(Path(paths['runner_dir']))
        except (PackageError, mokbuild.BuildError) as e:
            problems.append(f'runner_dir: {e}')
    return problems


def copy(source, target):
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)


# Run by the Python that goes into the installer: the archive needs a zstd window of up to 2 GB, which Windows' own tar and
# Python before 3.14 cannot read. Only the wanted files are written.
UNZSTD = """
import re, sys, tarfile
from compression.zstd import DecompressionParameter
from pathlib import Path
target, wanted = Path(sys.argv[2]), re.compile(sys.argv[3])
with tarfile.open(sys.argv[1], 'r:zst', options={DecompressionParameter.window_log_max: 31}) as tar:
    for member in tar:
        if member.isfile() and wanted.fullmatch(member.name):
            path = target / member.name.split('/', 1)[1]
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(tar.extractfile(member).read())
"""


def unpack_llvm(archive, target, python):
    if archive.name.endswith('.zst'):
        subprocess.run([str(python), '-I', '-B', '-c', UNZSTD, str(archive), str(target), LLVM_FILES.pattern], check=True)
    else:
        with tarfile.open(archive) as tar:
            take(((m.name, lambda m=m: tar.extractfile(m).read()) for m in tar if m.isfile()), target)
    if not all((target / 'bin' / n).is_file() for n in ('clang.exe', 'lld-link.exe')) or not list(target.glob('lib/clang/*/include/immintrin.h')):
        raise PackageError('the LLVM archive does not have the expected files')


def take(members, target):
    for name, read in members:
        if LLVM_FILES.fullmatch(name):
            path = target / name.split('/', 1)[1]
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(read())


def stage(repo, paths, out):
    if out.exists():
        shutil.rmtree(out)
    app, kit = out / 'app', out / 'kit'
    crt = {p.name.lower(): p for p in Path(paths['crt_dir']).glob('*.dll')}
    make_kit.make(repo, kit)
    # Not in app/: mokbuild.py copies the chosen one there. The others stay in kit/, so that a change needs no internet.
    for runner in check_runners(Path(paths['runner_dir'])):
        for name in (mokbuild.RUNNER, mokbuild.RUNNER_NOTE):
            copy(runner / name, kit / 'runner' / runner.name / name)
        for dll in runner_dlls(runner, crt):  # the same for all of them
            if (app / dll.name).is_file() and sha256(app / dll.name) != sha256(dll):
                raise PackageError(f'{dll} differs from the one of another build; build all of them with the same libraries')
            copy(dll, app / dll.name)
    for name in CRT_DLLS:
        copy(crt[name], app / name)
    copy(Path(paths['launcher']), app / 'MarkOfKriLauncher.exe')
    copy(Path(paths['launcher']).with_name('MokPcCheck.exe'), app / 'MokPcCheck.exe')
    copy(Path(paths['setup']), out / 'MokSetup.exe')
    for name in ('ps2_analyzer.exe', 'ps2_recomp.exe'):
        hits = list(Path(paths['tools_dir']).rglob(name))
        if len(hits) != 1:
            raise PackageError(f'{name}: {len(hits)} found below tools_dir, one is needed')
        copy(hits[0], kit / 'bin' / name)
    with zipfile.ZipFile(paths['python_archive']) as z:
        z.extractall(kit / 'python')
    unpack_llvm(Path(paths['llvm_archive']), kit / 'llvm', kit / 'python' / 'python.exe')
    for exe in (kit / 'bin').glob('*.exe'):  # these need the C++ runtime beside them, unless they were linked to it statically
        for name in imports(exe):
            if name in crt:
                copy(crt[name], kit / 'bin' / name)
            elif not SYSTEM_DLLS.fullmatch(name):
                raise PackageError(f'{exe.name} needs {name}')
    copy(HERE / 'engine' / 'mokbuild.py', kit / 'mokbuild.py')
    copy(repo / 'launcher' / 'assets' / 'MarkOfKri.ico', out / 'MarkOfKri.ico')
    copy(repo / 'LICENSE.md', out / 'licenses' / 'LICENSE')
    for name in ('CREDITS.md', 'THIRD_PARTY_NOTICES.md'):
        copy(repo / name, out / 'licenses' / name)
    shutil.copytree(repo / 'licenses', out / 'licenses' / 'texts')
    shutil.copytree(HERE / 'licenses', out / 'licenses' / 'installer', ignore=shutil.ignore_patterns('*.py'))
    copy(repo / 'launcher' / 'assets' / 'Shojumaru-OFL.txt', out / 'licenses' / 'installer' / 'Shojumaru-OFL.txt')


def write_payload(out, version):
    (out / 'app' / 'version.txt').write_text(version + '\n', encoding='utf-8')  # read by the launcher and by crash reports
    files = {p.relative_to(out).as_posix(): [p.stat().st_size, sha256(p)] for p in sorted(out.rglob('*')) if p.is_file()}
    # kit_id: when it changes, the player's game is built again. The game does not depend on kit/runner/.
    kit = hashlib.sha256(json.dumps([[n, f[1]] for n, f in files.items() if n.startswith('kit/') and not n.startswith('kit/runner/')]).encode()).hexdigest()[:16]
    (out / 'payload.json').write_text(json.dumps({'version': version, 'kit_id': kit, 'files': files}, indent=1), encoding='utf-8')
    # The uninstaller deletes exactly these files, so that nothing of the player's goes with them.
    lines = [f'Delete "$INSTDIR\\{n}"'.replace('/', '\\') for n in [*files, 'payload.json']]
    folders = sorted({q.as_posix() for n in files for q in Path(n).parents if q.as_posix() != '.'}, key=len, reverse=True)
    lines += [f'RMDir "$INSTDIR\\{n}"'.replace('/', '\\') for n in folders]
    return files, kit, '\n'.join(lines) + '\n'


def listed(launcher, switch, file, columns):
    file.unlink(missing_ok=True)
    subprocess.run([str(launcher), switch, str(file)], timeout=60, check=True)
    rows = [line.split('\t') for line in file.read_text(encoding='utf-8').splitlines()] if file.is_file() else []
    if not rows or any(len(row) != columns for row in rows):
        raise PackageError(f'{launcher} {switch} gave no usable list')
    return rows


def renderer_script(launcher, folder):
    """The renderers for MarkOfKri.nsi, from the launcher that is packed."""
    rows = listed(launcher, '--list-renderers', folder / 'renderers.txt', 4)
    here = tuple(row[0] for row in rows if row[3] == '1')
    if here != mokbuild.RENDERERS:
        raise PackageError(f'the launcher knows the renderers {here}, engine/mokbuild.py {mokbuild.RENDERERS}')
    if len(rows) > 3:
        raise PackageError('the page of the setup has room for three renderers')
    text = '!macro RendererEach MACRO\n'
    for i, (name, word, label, now) in enumerate(rows):
        text += f'  !insertmacro ${{MACRO}} {name} "{word}" "{label.replace("&", "&&")}" {i} {now}\n'
    (folder / 'renderers.nsh').write_text(text + '!macroend\n', encoding='utf-8-sig')


def addon_script(launcher, folder):
    """The add-ons for MarkOfKri.nsi, from the launcher that is packed, so that both always know the same ones."""
    rows = listed(launcher, '--list-addons', folder / 'addons.txt', 7)
    pages = list(dict.fromkeys(row[1] for row in rows))
    if len(pages) != 2 or max(sum(row[1] == page for row in rows) for page in pages) > 6:
        raise PackageError(f'the setup has two pages for add-ons with room for six each; the launcher lists {[row[:2] for row in rows]}')
    text = ''.join(f'!define ADDON_TITLE_{i + 1} "{page.lower()}"\n' for i, page in enumerate(pages)) + '!macro AddOnEach MACRO\n'
    count = dict.fromkeys(pages, 0)
    for name, page, preset, needs, label, line, vulkan in rows:
        label = label.replace('&', '&&')  # one & would underline the next letter
        text += f'  !insertmacro ${{MACRO}} {name} {pages.index(page) + 1} {count[page]} {preset} "{needs}" "{label}" "{line.replace("&", "&&")}" {vulkan}\n'
        count[page] += 1
    (folder / 'addons.nsh').write_text(text + '!macroend\n', encoding='utf-8-sig')


def same_lists(setup, folder):
    """The setup's window has the names of the add-ons and renderers in it; an older one would show other pages than the packed launcher."""
    data = setup.read_bytes()
    words = [w for file, columns in (('addons.txt', (4, 5)), ('renderers.txt', (2,))) for line in (folder / file).read_text(encoding='utf-8').splitlines()
             for w in (line.split('\t')[c] for c in columns)]
    missing = [w for w in words if w.encode() not in data]
    if missing:
        raise PackageError(f'MokSetup.exe is older than the launcher; run setup/build_setup.cmd again. It does not know: {missing}')


def main():
    parser = argparse.ArgumentParser(description='Puts the installer together.')
    parser.add_argument('--config', type=Path, required=True)
    parser.add_argument('--repo', type=Path, default=HERE.parent, help='clean copy of the port (default: the folder above installer/)')
    parser.add_argument('--out', type=Path, default=HERE / 'dist')
    parser.add_argument('--version', default='0.0.0')
    parser.add_argument('--check', action='store_true')
    parser.add_argument('--stage-only', action='store_true')
    args = parser.parse_args()
    if not re.fullmatch(r'\d+\.\d+\.\d+(-[0-9A-Za-z.]+)?', args.version):
        parser.error('--version must look like 1.2.3 or 1.2.3-alpha')
    downloads = json.loads((HERE / 'downloads.json').read_text(encoding='utf-8'))
    paths = json.loads(args.config.read_text(encoding='utf-8'))
    base = args.config.resolve().parent
    paths = {k: str(base / v) if v else '' for k, v in paths.items()}
    try:
        problems = check_inputs(paths, downloads)
        makensis = Path(paths.get('makensis') or r'C:\Program Files (x86)\NSIS\makensis.exe')
        if not makensis.is_file() and not args.stage_only:
            problems.append(f'makensis.exe not found: {makensis}')
        if problems:
            raise PackageError('not ready:\n  ' + '\n  '.join(problems))
        if args.check:
            print('ready: every input is there and the downloads match')
            return
        out = args.out.resolve()
        out.mkdir(parents=True, exist_ok=True)
        payload = out / 'payload'
        icon = args.repo.resolve() / 'launcher' / 'assets' / 'MarkOfKri.ico'
        make_art.make_welcome(out / 'welcome.bmp', icon)
        if icon.read_bytes()[-4000:] not in Path(paths['setup']).read_bytes():
            raise PackageError('MokSetup.exe has an older icon; run setup/build_setup.cmd again')
        stage(args.repo.resolve(), paths, payload)
        found = scan(payload, [getpass.getuser(), str(args.repo.resolve()), args.repo.resolve().as_posix(), str(base), base.as_posix()])
        found += game_art(payload, args.repo.resolve())
        if found:
            raise PackageError('files that must not be released:\n  ' + '\n  '.join(f'{p}: {why}' for p, why in found))
        files, kit, removal = write_payload(payload, args.version)
        (out / 'uninstall_files.nsh').write_text(removal, encoding='utf-8-sig')
        addon_script(Path(paths['launcher']), out)
        renderer_script(Path(paths['launcher']), out)
        same_lists(Path(paths['setup']), out)
        size = sum(f[0] for f in files.values())
        print(f'payload: {len(files)} files, {size >> 20} MB, kit {kit}')
        if args.stage_only:
            return
        target = out / f'MarkOfKri_Setup_{args.version}.exe'
        subprocess.run([str(makensis), '/INPUTCHARSET', 'UTF8', '/WX', f'/DVERSION={args.version}', f'/DNUMBER={args.version.split("-")[0]}', f'/DPAYLOAD={payload}', f'/DWELCOME={out / "welcome.bmp"}', f'/DOUTPUT={target}',
                        f'/DREMOVAL={out / "uninstall_files.nsh"}', f'/DADDONS={out / "addons.nsh"}', f'/DRENDERERS={out / "renderers.nsh"}', str(HERE / 'MarkOfKri.nsi')], check=True)
        print(f'{target}\n  {target.stat().st_size >> 20} MB, SHA-256 {sha256(target)}')
    except (PackageError, mokbuild.BuildError, make_kit.KitError, OSError, subprocess.CalledProcessError) as e:
        sys.exit(f'build_installer: {e}')


if __name__ == '__main__':
    main()
