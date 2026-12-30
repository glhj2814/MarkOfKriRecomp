#!/usr/bin/env python3
"""Installs, builds, updates and removes with a real setup exe and your own copy of the game (which is only read).

usage: python test_install.py --setup <MarkOfKri_Setup_x.exe> --iso <image> --elf <SCUS_971.40> --work <new folder> [--jobs 4]

Everything goes to --work, also the "desktop" and the Start menu entries; the uninstall key has a name of its own
(MOK_TEST_DESKTOP, see MarkOfKri.nsi). The last step checks that they are gone. A run compiles the game twice, which takes a while.
"""
import argparse
import ctypes
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import threading
import time
import winreg
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / 'engine')]
sys.dont_write_bytecode = True
import mokbuild
import setup_window as sw
from test_engine import make_iso, pc_answer

KEY = r'Software\Microsoft\Windows\CurrentVersion\Uninstall\MarkOfKriPortTest'
ICON = HERE.parents[1] / 'launcher' / 'assets' / 'MarkOfKri.ico'
EMBLEM = 'original/look/MarkOfKri_emblem.ico'  # made from the player's disc, so the uninstaller removes it like SCUS_971.40
failed = []
most = [0]  # compilers at once in the last engine()


def check(ok, what):
    print(f'{time.strftime("%H:%M:%S")} {"ok  " if ok else "FAIL"} {what}', flush=True)
    if not ok:
        failed.append(what)


def registered():
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, KEY) as k:
            return winreg.QueryValueEx(k, 'InstallLocation')[0]
    except OSError:
        return None


def install(root, *switches):
    return subprocess.run(' '.join([f'"{a.setup}"', '/S', *switches, f'/D={root}']), env=env, timeout=600).returncode


def uninstall(root, *switches):
    assert work in root.parents
    subprocess.run([str(root / 'uninstall.exe'), '/S', *switches], env=env, timeout=60)
    end = time.time() + 60
    while time.time() < end and ((root / 'uninstall.exe').exists() or registered()):
        time.sleep(0.2)
    time.sleep(1)


class Memory(ctypes.Structure):
    _fields_ = [('basic', ctypes.c_uint64 * 8), ('io', ctypes.c_uint64 * 6), ('process_limit', ctypes.c_size_t), ('job_limit', ctypes.c_size_t),
                ('process_peak', ctypes.c_size_t), ('job_peak', ctypes.c_size_t)]


def engine(root, *args):
    """(exit code, events, seconds, peak memory of all its processes, peak size of work/)"""
    kernel = ctypes.WinDLL('kernel32')
    kernel.CreateJobObjectW.restype = ctypes.c_void_p
    job = ctypes.c_void_p(kernel.CreateJobObjectW(None, None))
    start = time.time()
    p = subprocess.Popen([str(root / 'kit/python/python.exe'), '-I', '-B', str(root / 'kit/mokbuild.py'), *map(str, args), '--json'],
                         stdout=subprocess.PIPE, env=env)
    kernel.AssignProcessToJobObject(job, ctypes.c_void_p(int(p._handle)))
    peak, busy = [0, 0], True

    def sample():
        while busy:
            size = 0
            for f in (root / 'work').rglob('*'):
                try:
                    size += f.stat().st_size
                except OSError:
                    pass
            peak[0], peak[1] = max(peak[0], size), max(peak[1], compilers(job))
            if peak[1] > a.jobs:
                kernel.TerminateJobObject(job, 99)
            time.sleep(3)
    thread = threading.Thread(target=sample)
    thread.start()
    events = [json.loads(line) for line in p.communicate()[0].decode().splitlines()]
    busy = False
    seconds = time.time() - start
    thread.join()
    memory = Memory()
    kernel.QueryInformationJobObject(job, 9, ctypes.byref(memory), ctypes.sizeof(memory), None)
    kernel.CloseHandle(job)
    most[0] = peak[1]
    return p.returncode, events, seconds, memory.job_peak, peak[0]


def tree(folder):
    return {p.relative_to(folder).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest() for p in folder.rglob('*') if p.is_file()}


def icon_pixels(file, number, size):
    """The icon of that size as Windows takes it from an .ico or .exe"""
    user, gdi = ctypes.WinDLL('user32'), ctypes.WinDLL('gdi32')
    handle, ident = ctypes.c_void_p(), ctypes.c_uint()
    if user.PrivateExtractIconsW(str(file), number, size, size, ctypes.byref(handle), ctypes.byref(ident), 1, 0) != 1 or not handle:
        return None
    user.GetDC.restype = gdi.CreateCompatibleDC.restype = gdi.CreateDIBSection.restype = gdi.SelectObject.restype = ctypes.c_void_p
    dc = ctypes.c_void_p(gdi.CreateCompatibleDC(None))
    head = ctypes.create_string_buffer(struct.pack('<IiiHHIIiiII', 40, size, -size, 1, 32, 0, 0, 0, 0, 0, 0), 64)
    bits = ctypes.c_void_p()
    bitmap = ctypes.c_void_p(gdi.CreateDIBSection(dc, head, 0, ctypes.byref(bits), None, 0))
    gdi.SelectObject(dc, bitmap)
    user.DrawIconEx(dc, 0, 0, handle, size, size, 0, None, 3)
    gdi.GdiFlush()
    pixels = ctypes.string_at(bits, size * size * 4)
    gdi.DeleteDC(dc), gdi.DeleteObject(bitmap), user.DestroyIcon(handle)
    return pixels


def check_icon(what, file, number=0):
    good = [size for size in (16, 32, 256) if (p := icon_pixels(file, number, size)) and any(p) and p == icon_pixels(ICON, 0, size)]
    check(good == [16, 32, 256], f'{what}: the port\'s icon at 16, 32 and 256 from {file} (equal: {good})')


def link_icon(link_file):
    with mokbuild.ShellLink() as link:
        link.target(link_file)
        file, number = link.icon()
    return (file, number) if str(file) != '.' else (None, 0)


def links():
    return sorted(p.name for p in desktop.iterdir())


def compilers(job=None):
    """The compilers of this test: those in the job, or without one those started from its work folder. Others on the PC do not count"""
    kernel, own = ctypes.WinDLL('kernel32'), None
    kernel.OpenProcess.restype = ctypes.c_void_p
    if job:
        ids = (ctypes.c_size_t * 1025)()  # two 32 bit counters, then the process ids
        kernel.QueryInformationJobObject(job, 3, ctypes.byref(ids), ctypes.sizeof(ids), None)
        own = {str(n) for n in ids[1:1 + (ids[0] >> 32)]}

    def ours(pid):
        if own is not None:
            return pid in own
        handle, path, size = ctypes.c_void_p(kernel.OpenProcess(0x1000, False, int(pid))), ctypes.create_unicode_buffer(1024), ctypes.c_ulong(1024)
        found = handle and kernel.QueryFullProcessImageNameW(handle, 0, path, ctypes.byref(size))
        kernel.CloseHandle(handle)
        return bool(found) and path.value.lower().startswith(str(work).lower())
    out = subprocess.run(['tasklist', '/fo', 'csv', '/nh'], stdout=subprocess.PIPE).stdout.decode(errors='replace').lower()
    rows = [line.split('","') for line in out.splitlines()]
    return sum(r[0].strip('"') in ('clang.exe', 'lld-link.exe') and ours(r[1]) for r in rows if len(r) > 1)


p = argparse.ArgumentParser()
for name in ('setup', 'iso', 'elf', 'work'):
    p.add_argument('--' + name, type=Path, required=True)
p.add_argument('--jobs', type=int, default=4, help='compilers at the same time')
p.add_argument('--quick', action='store_true', help='without building the game: install, add-ons, wrong copies, uninstall')
a = p.parse_args()
a.setup, a.iso, a.elf, work = (p.resolve() for p in (a.setup, a.iso, a.elf, a.work))
if registered():
    sys.exit('another run of this test left its install: ' + registered())
work.mkdir(parents=True)
desktop = work / 'desktop'
desktop.mkdir()
MENU = work / 'desktop menu'
env = {**os.environ, 'MOK_TEST_DESKTOP': str(desktop), 'MOK_TEST_JOBS': str(a.jobs)}
current = ctypes.c_void_p(-1)
ctypes.windll.kernel32.SetPriorityClass(current, 0x4000)  # below normal
game_before = [(f.stat().st_size, f.stat().st_mtime_ns) for f in (a.iso, a.elf)]
root, second = work / 'Mark of Kri tést', work / 'second'

# ---- install
code = subprocess.run([str(a.setup)], env=env, timeout=60).returncode  # MOK_TEST_DESKTOP is set, so this must not open its window
check(code == 2, f'in a test, the setup without /S ends at once and shows nothing (code {code})')
other = work / 'other files'
other.mkdir()
(other / 'mine.txt').write_text('x')
check(install(other) == 3 and tree(other).keys() == {'mine.txt'}, 'a folder with other files is refused (code 3) and left alone')
(other / 'uninstall.exe').write_text('of another program')
(other / 'kit').mkdir()
(other / 'kit/theirs.txt').write_text('x')
check(install(other) == 3 and len(tree(other)) == 3, 'so is the folder of another program that has an uninstall.exe and a kit folder')
start = time.time()
code = install(root, '/DESKTOPSHORTCUT')
check(code == 0, f'silent install into a folder with a space and an accent: code {code}, {time.time() - start:.0f} s, '
                 f'{sum(f.stat().st_size for f in root.rglob("*") if f.is_file()) >> 20} MB')
check((root / 'app/version.txt').read_text().strip() in a.setup.name, 'version.txt lies beside the game program')
check(engine(root, 'verify')[0] == 0, 'every installed file matches payload.json')
check(registered() == str(root) and MENU.is_dir(), 'uninstall key and Start menu entries')
check(links() == [], 'no desktop shortcut before the game is built')
settings = lambda: dict(l.strip().split('=', 1) for l in (root / 'data/pc_settings.ini').read_text(encoding='utf-8').splitlines() if '=' in l)
ticked = lambda: {k[6:] for k, v in settings().items() if k.startswith('addon.') and v == '1'}
subprocess.run([str(root / 'app/MarkOfKriLauncher.exe'), '--list-addons', str(work / 'addons.txt')], timeout=60, check=True)
addons = [l.split('\t') for l in (work / 'addons.txt').read_text(encoding='utf-8').splitlines()]
every, usual = {r[0] for r in addons}, {r[0] for r in addons if r[2] == '1'}

# ---- renderers
def renderers():
    """(renderers, first) of setup.ini, when the program and its note in app/ are that build"""
    values = mokbuild.read_ini(root / 'setup.ini').get('renderers', {})
    folder = root / 'kit/runner' / values.get('set', '').replace(',', '+')
    same = all((root / 'app' / n).read_bytes() == (folder / n).read_bytes() for n in ('ps2EntryRunner.exe', 'ps2EntryRunner.renderers'))
    return (values['set'], values['first']) if same else None


def answers(best, unusable=()):
    """From now on MokPcCheck.exe gives this answer; None: it fails; '': it really checks this PC."""
    env.pop('MOK_TEST_PC_CHECK', None)
    if best is None:
        env['MOK_TEST_PC_CHECK'] = 'fail'
    elif best:
        (work / 'pc.ini').write_text(pc_answer(best, unusable), encoding='ascii')
        env['MOK_TEST_PC_CHECK'] = str(work / 'pc.ini')


wish = lambda: settings()['renderer']
real = subprocess.run([str(root / 'app/MokPcCheck.exe'), '--format', 'ini'], stdout=subprocess.PIPE, timeout=100).stdout.decode()
best = real.split('recommended=')[1].split()[0]
check(renderers() == (best, best) and wish() == ('vulkan' if best == 'vulkan' else 'opengl'),
      f'a new install without a choice has what the check of this PC recommends: {renderers()}, renderer={wish()}')
fresh = work / 'fresh'
for switch, answer, want, word in (('', ('vulkan',), 'vulkan', 'vulkan'), ('', ('d3d11', ('vulkan',)), 'd3d11', 'opengl'), ('', ('cpu', ('vulkan', 'd3d11')), 'cpu', 'opengl'),
                                   ('', (None,), 'd3d11', 'opengl'), ('/RENDERERS=auto', ('vulkan',), 'vulkan', 'vulkan'),
                                   ('/RENDERERS=vulkan,d3d11', ('d3d11',), 'vulkan,d3d11', 'opengl'), ('/RENDERERS=cpu', ('vulkan',), 'cpu', 'opengl')):
    keep_root, root = root, fresh
    answers(*answer)
    code = install(root, switch, '/ADDONS=all')
    got = renderers()
    check(code == 0 and got and got[0] == want and (wish() == ('vulkan' if 'vulkan' in want else word)) and ticked() == every,
          f'new install {switch or "without a choice"}, the check says {answer[0]}: code {code}, {got}, renderer={wish()}, every add-on ticked')
    uninstall(root, '/DELETESETTINGS')
    check(not root.exists(), 'removed without a rest')
    root = keep_root
answers('vulkan')
for switch, code_wanted, want in (('/RENDERERS=d3d11', 0, 'd3d11'), ('', 0, 'd3d11'), ('/RENDERERS=vulkan,d3d11', 0, 'vulkan,d3d11'), ('', 0, 'vulkan,d3d11'), ('/RENDERERS=d3d12', 10, 'vulkan'),
                                  ('/RENDERERS=d3d11', 0, 'd3d11'), ('/RENDERERS=auto', 0, 'vulkan')):
    before = (root / 'data/pc_settings.ini').read_bytes()
    code = install(root, switch)
    check(code == code_wanted and renderers() and renderers()[0] == want and (root / 'data/pc_settings.ini').read_bytes() == before,
          f'installing over it, {switch or "no choice"}: code {code}, {renderers()}, settings unchanged')
(root / 'setup.ini').unlink()  # an install from before the choice, whose settings name OpenGL
text = (root / 'data/pc_settings.ini').read_text(encoding='utf-8')
(root / 'data/pc_settings.ini').write_text(text.replace('renderer=vulkan', 'renderer=opengl'), encoding='utf-8')
check(install(root) == 0 and renderers()[0] == 'vulkan,d3d11' and wish() == 'opengl', f'updating an install from before the choice: its renderer stays, the recommended one is added: {renderers()}')
code, events, *_ = engine(root, 'renderer', '--set', 'vulkan')  # as the launcher does it
check(code == 0 and renderers() == ('vulkan', 'vulkan') and engine(root, 'verify')[0] == 0, 'changed without the setup, as the launcher does it')
code = subprocess.run([str(root / 'app/MarkOfKriLauncher.exe'), '--set-addons', 'preset', '--settings', str(root / 'data/pc_settings.ini')], timeout=60).returncode
check(code == 0 and wish() == 'opengl', 'the wish in the settings file stays when only the other renderer is there')
(root / 'data/pc_settings.ini').unlink()
answers('')
check(install(root, '/DESKTOPSHORTCUT', '/RENDERERS=auto', '/ADDONS=preset') == 0, 'back to the start')
check(ticked() == usual and settings()['graphics.frame_rate'] == '1', f'a new install has the usual add-ons: {", ".join(sorted(usual))}')
for choice, want in (('none', set()), ('ray_tracing,fps_counter', {'ray_tracing', 'fps_counter', 'resolution'}), ('all', every)):
    code = install(root, '/ADDONS=' + choice)
    check(code == 0 and ticked() == want, f'installing over it with /ADDONS={choice}: code {code}, {len(ticked())} ticked')
(root / 'data/pc_settings.ini').write_text(''.join(f'{k}={v}\n' for k, v in {**settings(), 'graphics.aa': '5'}.items()), encoding='utf-8')
install(root, '/ADDONS=hdr')
before = (root / 'data/pc_settings.ini').read_bytes()
check(ticked() == {'hdr'} and settings()['graphics.aa'] == '5', 'changing the choice keeps the values of what is no longer ticked')
check(install(root) == 0 and (root / 'data/pc_settings.ini').read_bytes() == before, 'an update without a choice changes nothing')
check(install(root, '/ADDONS=nonsense') == 9 and (root / 'data/pc_settings.ini').read_bytes() == before, 'an unknown add-on: code 9, nothing changed')
check((root / 'MarkOfKri.ico').read_bytes() == ICON.read_bytes(), 'the installed icon is launcher/assets/MarkOfKri.ico')
check_icon('setup exe', a.setup)
check_icon('uninstaller', root / 'uninstall.exe')
check_icon('setup window', root / 'MokSetup.exe')
check_icon('Start menu, Mark of Kri', *link_icon(MENU / 'Mark of Kri.lnk'))
for name in ('Build or repair the game', 'Uninstall'):  # no icon of their own: Windows shows that of the program
    with mokbuild.ShellLink() as link:
        check_icon(f'Start menu, {name}', link.target(MENU / f'{name}.lnk'))
with winreg.OpenKey(winreg.HKEY_CURRENT_USER, KEY) as k:
    check_icon('list of installed apps', winreg.QueryValueEx(k, 'DisplayIcon')[0])

# ---- copies that cannot be used
elf = a.elf.read_bytes()
patched = elf[:200000] + bytes([elf[200000] ^ 1]) + elf[200001:]
for name, data, part in (('none.iso', None, 'cannot be opened'), ('Europe.iso', make_iso({'SCES_514.28': b'x'}), 'another region'),
                         ('music.iso', make_iso({'README.TXT': b'x'}), 'not a PlayStation 2'), ('patched.iso', make_iso({'SCUS_971.40': patched}), 'patched'),
                         ('SCUS_971.40', patched, 'not the unmodified'), ('game.zip', b'PK\3\4' + bytes(99), '.zip'),
                         ('cut.iso', make_iso({'SCUS_971.40': elf}, cut=900000), 'too early')):
    file = work / 'bad' / name
    file.parent.mkdir(exist_ok=True)
    if data is not None:
        file.write_bytes(data)
    code, events, *_ = engine(root, 'build', '--source', file)
    check(code == 3 and part in events[-1]['text'], f'{name}: refused: {events[-1]["text"]}')
shutil.rmtree(work / 'bad')
check(not (root / 'app/mok_game.dll').exists() and links() == [], 'nothing built and no shortcut after those')

if a.quick:
    uninstall(root)
    check('data/pc_settings.ini' in tree(root), 'uninstall keeps the settings and the add-on choice')
    before = (root / 'data/pc_settings.ini').read_bytes()
    check(install(root) == 0 and (root / 'data/pc_settings.ini').read_bytes() == before, 'installed again: the same choice')
    uninstall(root, '/DELETESETTINGS')
    check(not root.exists() and registered() is None, 'uninstall with /DELETESETTINGS leaves nothing')
    print(f'\n{len(failed)} failed' + ''.join('\n  ' + f for f in failed))
    sys.exit(bool(failed))

# ---- the full build
code, events, seconds, memory, disk = engine(root, 'build', '--source', a.iso)
check(code == 0 and events[-1].get('playable') is True, f'build from the disc image: code {code}, {seconds:.0f} s with {most[0]} compilers at once (allowed: {a.jobs}), '
      f'peak memory {memory >> 20} MB, peak work folder {disk >> 20} MB. {events[-1].get("text", "")}')
if code:
    sys.exit(1)
for e in events:
    if e['event'] in ('info', 'warning'):
        print('         ', e['text'])
check(not (root / 'work').exists(), 'the work folder is gone')
check(links() == ['Mark of Kri.lnk'], 'the desktop shortcut came after the build')
with mokbuild.ShellLink() as link:
    check(os.path.samefile(link.target(desktop / 'Mark of Kri.lnk'), root / 'app/MarkOfKriLauncher.exe'), 'it leads to the launcher')
game_icon = link_icon(desktop / 'Mark of Kri.lnk')[0]
made = [size for size in (16, 32, 256) if game_icon and (p := icon_pixels(game_icon, 0, size)) and any(p) and p != icon_pixels(ICON, 0, size)]
check(made == [16, 32, 256] and Path(game_icon) == root / 'data' / EMBLEM, f'desktop shortcut: an icon made here from the disc image, at {made}: {game_icon}')
ini = (root / 'app/launcher.ini').read_text(encoding='utf-8')
check(f'iso_path={a.iso}' in ini, 'launcher.ini names the disc image')

# ---- update and repair keep what is the player's
data = root / 'data'
for name, text in (('original/mc0/BASCUS-97140/save', 'save'), ('original/mc0.formatted', ''), ('original/mc1/x', 'y'), ('pc_settings.ini', 'a=1\n'),
                   ('mods/m/file', 'mod'), ('crash_log.txt', 'c'), ('crash_reports/1/report.txt', 'r')):
    (data / name).parent.mkdir(parents=True, exist_ok=True)
    (data / name).write_text(text)
keep, dll = tree(data), tree(root / 'app')['mok_game.dll']
(desktop / 'Mark of Kri.lnk').unlink()
(root / 'kit/mokbuild.py').write_text('damaged')
chosen = renderers()
check(install(root, '/DESKTOPSHORTCUT') == 0, 'installing over it')
check(tree(data) == keep, 'saves, the .formatted marker, settings, mods and crash reports are unchanged; no new marker')
check((root / 'app/launcher.ini').read_text(encoding='utf-8') == ini and tree(root / 'app')['mok_game.dll'] == dll, 'launcher.ini and the built game are kept')
check(chosen and renderers() == chosen, f'and the renderers: {chosen}')
code, events, seconds, *_ = engine(root, 'build', '--source', a.iso)
check(code == 0 and any('up to date' in e.get('text', '') for e in events), f'"Build or repair" finds the game up to date ({seconds:.0f} s)')
check(links() == [], 'the deleted shortcut did not come back')
(root / 'app/mok_game.dll').write_bytes(b'damaged')
check(engine(root, 'status')[1][-1]['built'] is False, 'a damaged mok_game.dll is noticed')
with open(root / 'app/ps2EntryRunner.exe', 'rb') as f:  # Python shares it for writing: lock it the way a running program does
    kernel = ctypes.WinDLL('kernel32')
    kernel.CreateFileW.restype = ctypes.c_void_p
    handle = ctypes.c_void_p(kernel.CreateFileW(str(root / 'app/ps2EntryRunner.exe'), 0x80000000, 1, None, 3, 0, None))
    check(install(root) == 7, 'the game is running: refused with code 7')
    check(engine(root, 'build', '--source', a.iso, '--quick')[0] == 7, 'and the build too')
    kernel.CloseHandle(handle)

# ---- uninstall keeps the saves
shutil.copyfile(a.elf, root / 'app/unknown.txt')
uninstall(root)
left = sorted(p.relative_to(root).as_posix() for p in root.rglob('*') if p.is_file())
print('          left:', left)
check(EMBLEM in keep and set(left) == {'data/' + n for n in keep if not n.endswith('SCUS_971.40') and n != EMBLEM} | {'app/launcher.ini', 'app/unknown.txt'},
      'uninstall leaves the saves, the marker, settings, mods, crash reports and a file it does not know, nothing else')
check(registered() is None and not MENU.exists(), 'the key and the Start menu entries are gone')
(root / 'app/unknown.txt').unlink()
check(install(root) == 0 and tree(data) == {n: h for n, h in keep.items() if not n.endswith('SCUS_971.40') and n != EMBLEM}, 'installed again: the saves are still there')
uninstall(root, '/DELETESETTINGS')
check(set(tree(root)) == {'data/' + n for n in keep if n.startswith(('original/mc', 'crash'))}, '/DELETESETTINGS alone keeps saves and crash reports')
check(install(root) == 0, 'installed again')
uninstall(root, '/DELETESAVES', '/DELETEREPORTS', '/DELETESETTINGS')
check(not root.exists(), 'uninstall with all three /DELETE switches leaves nothing' + (f': {[str(p) for p in root.rglob("*")]}' if root.exists() else ''))

# ---- the window: the program file alone, stop in the middle, go on
check(install(second) == 0, 'a second install, without the shortcut switch')
v = sw.Window(second / 'MokSetup.exe', '--source', a.elf, env=env)
check(v.checked(sw.SHORTCUT) and v.enabled(sw.SHORTCUT) and not v.enabled(sw.PLAY), 'window: the shortcut box is offered; Play is off')
v.press(sw.BUILD)
check(v.wait(lambda: v.text(sw.TEXT).startswith('Compiling') and v.bar() >= 20, 7200), f'window: building: {v.text(sw.STEP)} / {v.text(sw.TEXT)}')
note = v.text(sw.NOTE)
check('not to play' in note, f'window: the program alone gives a warning: {note}')
running = compilers()
check(running <= a.jobs, f'{running} compilers at once')
v.picture(work / 'window_building.bmp')
v.press(sw.BUILD)  # now "Stop"
check(v.wait(lambda: v.enabled(sw.BROWSE), 20) and v.text(sw.STEP) == 'Stopped' and v.text(sw.BUILD) == 'Try again', f'window: {v.text(sw.STEP)}: {v.text(sw.TEXT)}')
time.sleep(1)
check(compilers() == 0, 'no compiler is left running')
finished = len(list((second / 'work/obj').glob('*.obj')))
check(finished > 0 and not (second / 'app/mok_game.dll').exists() and links() == [], f'{finished} finished pieces kept, no game, no shortcut')
start = time.time()
v.press(sw.BUILD)
v.wait(lambda: v.text(sw.STEP) in ('Finished',) or v.text(sw.BUILD) == 'Try again', 7200)
check(v.text(sw.STEP) == 'Finished' and v.wait(lambda: v.enabled(sw.PLAY), 10), f'window: second try after {time.time() - start:.0f} s: {v.text(sw.STEP)}. {v.text(sw.TEXT)}')
log = sorted((second / 'logs').glob('*.log'))[-1].read_text(encoding='utf-8')
check('Using the code already generated' in log, 'it went on where it was')
check(links() == ['Mark of Kri.lnk'], 'the shortcut came now')
v.picture(work / 'window_done.bmp')
check(v.close() == 0, 'the window closes')
v = sw.Window(second / 'MokSetup.exe', env=env)
check(v.checked(sw.SHORTCUT) and not v.enabled(sw.SHORTCUT), 'opened again: the shortcut is there, so the box is ticked and fixed')
v.close()
(desktop / 'Mark of Kri.lnk').unlink()
v = sw.Window(second / 'MokSetup.exe', env=env)
check(not v.checked(sw.SHORTCUT) and v.enabled(sw.SHORTCUT), 'after the owner deleted it: the box is not ticked')
v.press(sw.SHORTCUT), v.type(sw.PATH, str(a.elf)), v.press(sw.BUILD)
check(v.wait(lambda: v.text(sw.STEP) == 'Finished' and v.enabled(sw.PLAY), 120) and links() == ['Mark of Kri.lnk'], 'ticked again on purpose: made again')
v.close()
check('iso_path=\n' in (second / 'app/launcher.ini').read_text(encoding='utf-8'), 'launcher.ini has no disc image yet')
check(game_before == [(f.stat().st_size, f.stat().st_mtime_ns) for f in (a.iso, a.elf)], 'the copy of the game was not changed')
print(f'\n{len(failed)} failed' + ''.join('\n  ' + f for f in failed))
print(f'{second} is still installed, for trying the game; "uninstall.exe /S" there removes it.')
sys.exit(bool(failed))
