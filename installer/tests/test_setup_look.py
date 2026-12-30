#!/usr/bin/env python3
"""Uses the setup's window (setup/setup_look.h) as a player would, from the real setup exe to the uninstaller.

usage: python test_setup_look.py --setup <MarkOfKri_Setup_x.exe> --iso <image> --elf <SCUS_971.40> --work <new folder>
                                 [--only <parts of names>] [--real-build]

The long build is a stand-in (this file with --engine); --real-build also runs the real one up to the first compiled pieces and stops it.
Windows are hidden and on a desktop of their own. Everything goes to --work, as in test_install.py. Pictures: <work>/shots.
Those with "game" in their names hold art from the image: never publish them.
"""
import ctypes
import json
import os
import shutil
import subprocess
import sys
import time
import winreg
from ctypes import wintypes as w
from pathlib import Path

HERE = Path(__file__).resolve()
KEY = r'Software\Microsoft\Windows\CurrentVersion\Uninstall\MarkOfKriPortTest'


def stand_in():
    """Talks like mokbuild.py build --json. MOK_TEST_BUILD: silent (a minute without a word), killed (the first time), error."""
    root = Path(sys.argv[sys.argv.index('--root') + 1])
    how = os.environ.get('MOK_TEST_BUILD', '')
    quick = float(os.environ.get('MOK_TEST_PACE', '0.02'))
    log = root / 'logs/stand_in.log'
    log.parent.mkdir(exist_ok=True)
    log.write_text('stand-in\n')
    before = root / 'work/pieces'

    def say(event, **more):
        print(json.dumps({'event': event, **more}), flush=True)
    say('log', path=str(log))
    steps = ['Checking the program files', 'Checking your copy of the game', 'Recompiling', 'Compiling (the long part)', 'Linking', 'Finishing']
    for n, text in enumerate(steps, 1):
        say('step', n=n, of=6, text=text)
        if n == 4:
            start = int(before.read_text()) if before.is_file() else 0
            if start:
                say('info', text=f'{start} finished pieces are used again')
            for i in range(start, 101):
                say('progress', percent=i, text=f'{i * 34 // 10} of 340 pieces')
                time.sleep(quick)
                if i == 40 and how == 'silent':
                    time.sleep(62)
                if i == 60 and how == 'killed' and not start:
                    before.parent.mkdir(exist_ok=True)
                    before.write_text('60')
                    k = ctypes.WinDLL('kernel32')
                    k.GetCurrentProcess.restype = ctypes.c_void_p
                    k.TerminateProcess(ctypes.c_void_p(k.GetCurrentProcess()), 0xC0000005)
                if i == 30 and how == 'error':
                    say('error', code=6, text='A piece could not be compiled', hint='Free some memory and try again.', log=str(log))
                    sys.exit(6)
        time.sleep(quick * 5)
    before.unlink(missing_ok=True)  # the real one deletes its unfinished work as well
    say('done', playable=not sys.argv[sys.argv.index('--source') + 1].upper().endswith('971.40'))


class Startup(ctypes.Structure):
    _fields_ = [('cb', w.DWORD), ('r', w.LPWSTR), ('desktop', w.LPWSTR), ('title', w.LPWSTR), *((n, w.DWORD) for n in 'x y xs ys xc yc fill flags'.split()),
                ('show', w.WORD), ('r2', w.WORD), ('r3', ctypes.c_void_p), ('i', ctypes.c_void_p), ('o', ctypes.c_void_p), ('e', ctypes.c_void_p)]


class Started(ctypes.Structure):
    _fields_ = [('p', ctypes.c_void_p), ('t', ctypes.c_void_p), ('pid', w.DWORD), ('tid', w.DWORD)]


class Limit(ctypes.Structure):
    _fields_ = [('a', ctypes.c_int64 * 2), ('flags', w.DWORD), ('b', ctypes.c_size_t * 2), ('n', w.DWORD), ('c', ctypes.c_size_t), ('d', w.DWORD * 2),
                ('io', ctypes.c_uint64 * 6), ('m', ctypes.c_size_t * 4)]


class Desktop:
    """A desktop nobody sees. Programs started there cannot show anything or take the keyboard, and end with this one."""

    def __init__(self):
        self.user, self.kernel = ctypes.WinDLL('user32', use_last_error=True), ctypes.WinDLL('kernel32', use_last_error=True)
        self.user.CreateDesktopW.restype = self.kernel.CreateJobObjectW.restype = ctypes.c_void_p
        self.name = f'mok_setup_look_{os.getpid()}'
        self.handle = self.user.CreateDesktopW(self.name, None, None, 0, 0x10000000, None)
        self.job = ctypes.c_void_p(self.kernel.CreateJobObjectW(None, None))
        self.seen = set()  # every window that was visible there at any time
        limit = Limit(flags=0x2000)
        assert self.handle and self.kernel.SetInformationJobObject(self.job, 9, ctypes.byref(limit), ctypes.sizeof(limit))

    def windows(self):
        """[(class, title)] of what would be visible"""
        found = []

        @ctypes.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
        def each(hwnd, _):
            if self.user.IsWindowVisible(w.HWND(hwnd)):
                kind, title = ctypes.create_unicode_buffer(100), ctypes.create_unicode_buffer(200)
                self.user.GetClassNameW(w.HWND(hwnd), kind, 100), self.user.InternalGetWindowText(w.HWND(hwnd), title, 200)
                found.append((kind.value, title.value))
            return True
        self.user.EnumDesktopWindows(ctypes.c_void_p(self.handle), each, 0)
        return found

    def run(self, command, more, seconds, until=None):
        """Exit code; None when stopped after `seconds`, or as soon as until() is true."""
        block = ctypes.create_unicode_buffer('\0'.join(f'{k}={v}' for k, v in sorted({**env, **more}.items(), key=lambda x: x[0].upper())) + '\0')
        si, pi = Startup(cb=ctypes.sizeof(Startup), desktop=self.name), Started()
        if not self.kernel.CreateProcessW(None, ctypes.create_unicode_buffer(command), None, None, False, 0x08004404, block, str(work), ctypes.byref(si), ctypes.byref(pi)):
            raise OSError(ctypes.get_last_error(), command)
        self.kernel.AssignProcessToJobObject(self.job, ctypes.c_void_p(pi.p))
        self.kernel.ResumeThread(ctypes.c_void_p(pi.t))
        end, code = time.time() + seconds, w.DWORD(259)
        while time.time() < end and not (until and until()):
            self.seen |= set(self.windows())
            self.kernel.GetExitCodeProcess(ctypes.c_void_p(pi.p), ctypes.byref(code))
            if code.value != 259:
                return code.value
            time.sleep(0.1)
        if until:
            subprocess.run(['taskkill', '/T', '/F', '/PID', str(pi.pid)], capture_output=True)
        return None


failed = []


def wanted(name):
    return not a.only or any(part in name for part in a.only.split(','))


def check(ok, what):
    print(f'{time.strftime("%H:%M:%S")} {"ok  " if ok else "FAIL"} {what}', flush=True)
    if not ok:
        failed.append(what)


def script(name, text):
    file = shots / f'{name}.txt'
    file.write_text(text.replace('{iso}', str(a.iso)).replace('{elf}', str(a.elf)).replace('{work}', str(work)), encoding='utf-8')
    Path(f'{file}.log').unlink(missing_ok=True)
    return file


def judged(name, file, code, want=0):
    log = Path(f'{file}.log')
    lines = log.read_text(encoding='utf-8').splitlines() if log.is_file() else []
    bad = [x for x in lines if 'FAIL' in x or 'visible: YES' in x]
    check(code == want and bool(lines) and lines[-1] == '0 failed', f'{name}: code {code}, {sum("PASS" in x for x in lines)} passed' + ''.join('\n       ' + x for x in bad))


def play(name, command, text, more={}, size='760 700', scale='1', seconds=900):
    """Runs `command`, a setup or uninstaller, and lets its window do `text`."""
    if not wanted(name):
        return
    file = script(name, text)
    desk.seen.clear()
    judged(name, file, desk.run(command, {'MOK_TEST_ENGINE': str(HERE), 'MOK_TEST_SETUP': f'--script "{file}" --size {size} --scale {scale}', **more}, seconds))
    check(not desk.seen, f'{name}: no window of NSIS or anything else at any time: {desk.seen}')


def window(name, args, text, more={}, size='760 700', scale='1', seconds=300):
    """Runs the window by itself."""
    if not wanted(name):
        return
    file = script(name, text)
    judged(name, file, desk.run(f'"{exe}" {args} --script "{file}" --size {size} --scale {scale}', {'MOK_TEST_ENGINE': str(HERE), **more}, seconds))


def registered():
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, KEY) as k:
            return winreg.QueryValueEx(k, 'InstallLocation')[0]
    except OSError:
        return None


def settings(root):
    lines = (root / 'data/pc_settings.ini').read_text(encoding='utf-8').splitlines()
    return dict(x.split('=', 1) for x in lines if '=' in x)


def main():
    root, other = work / 'Mark of Kri', work / 'other files'
    other.mkdir(exist_ok=True)
    (other / 'letter.txt').write_text('not ours')
    (work / 'wrong.iso').write_bytes(bytes(3 << 20))
    (work / 'short.txt').write_text('hello')
    setup = f'"{a.setup}"'

    play('1_keyboard', setup, rf'''
expect page disc
shot plain_1_disc
disc {{work}}\short.txt
wait text not
shot plain_1_disc_wrong
disc {{work}}\wrong.iso
wait text not
key enter
expect page disc
disc {{elf}}
wait text only the program of the game
shot plain_1_disc_program
disc {{iso}}
wait focus NEXT
smooth 0.5
shot game_1_disc
key enter
wait page licence
shot game_2_licence
key pgdn 3
shot game_2_licence_down
key esc
wait page disc
press NEXT
wait page licence
press I AGREE
wait page folder
folder {other}
press NEXT
wait text already contains other files
shot game_3_folder_wrong
folder Q:\nowhere\port
press NEXT
wait text no drive
folder {root}
press Make a desktop shortcut once the game is built
press Make a desktop shortcut once the game is built
shot game_3_folder
press NEXT
wait page renderers
patience 90
wait focus NEXT
shot game_4_renderers
key esc
wait page folder
press NEXT
wait page renderers
wait focus NEXT
key enter
wait page addons
shot game_5_addons
press Untick all
press Tick all
press Untick all
press Higher resolution
shot game_5_addons_one
press INSTALL
wait page work
shot game_6_copying
close
expect text cannot be stopped
patience 300
wait text Step 4 of 6
shot game_7_building
wait page done
smooth 0.5
shot game_8_done
press Close
wait closed
''', {'MOK_TEST_PACE': '0.08'})
    if wanted('1_keyboard'):
        check((registered() or '').lower() == str(root).lower() and (root / 'app/MarkOfKriLauncher.exe').is_file(), f'installed and registered: {registered()}')
        ticked = {k for k, v in settings(root).items() if k.startswith('addon.') and v != '0'}
        check(ticked == {'addon.resolution'}, f'only the ticked add-on is on: {ticked}')
        ini = (root / 'setup.ini').read_bytes().decode('utf-16' if (root / 'setup.ini').read_bytes()[:2] == b'\xff\xfe' else 'utf-8')
        check('wanted' in ini and 'set=' in ini, f'shortcut and renderers are stored: {ini.split()}')
        check((other / 'letter.txt').is_file() and len(list(other.iterdir())) == 1, 'the folder with other files is untouched')

    # The same folder again, with a controller; the build is silent for a minute, then one is killed and goes on.
    play('2_controller', setup, f'''
input pad
disc {{iso}}
wait focus NEXT
pad a
wait page licence
pad stick
shot game_2_licence_controller
pad a
wait page folder
folder {root}
press NEXT
wait page renderers
patience 90
wait focus NEXT
pad b
wait page folder
press NEXT
wait page renderers
wait focus NEXT
pad a
wait page addons
press INSTALL
patience 300
wait text 136 of 340
smooth 0.5
pause 20
shot game_7_silent_step
wait text 204 of 340
smooth 0.5
wait page done
press Close
wait closed
''', {'MOK_TEST_BUILD': 'silent'})
    play('3_killed', setup, f'''
input mouse
disc {{iso}}
wait focus NEXT
press NEXT
wait page licence
press I AGREE
wait page folder
folder {root}
press NEXT
wait page renderers
patience 90
wait focus NEXT
press NEXT
wait page addons
press INSTALL
patience 300
wait page failed
expect text ended unexpectedly
expect text stand_in.log
shot game_9_ended
press TRY AGAIN
wait text finished pieces are used again
press Stop
wait text Stop building?
shot game_9_stop_question
press Go on
press Stop
press Stop
wait page failed
expect text Stopped
shot game_9_stopped
press TRY AGAIN
wait page done
press PLAY
wait closed
''', {'MOK_TEST_BUILD': 'killed', 'MOK_TEST_PACE': '0.1'})
    # Cancelled before anything was done
    if wanted('4_cancel'):
        file = script('4_cancel', '''
key esc
wait text Leave the setup?
shot plain_9_leave_question
key esc
expect page disc
close
press Leave
wait closed
''')
        code = desk.run(setup, {'MOK_TEST_SETUP': f'--script "{file}"'}, 120)
        judged('4_cancel', file, code)
    global exe
    exe = root / 'MokSetup.exe'
    if not exe.is_file():
        return
    copy = work / 'MokSetup.exe'
    shutil.copy2(exe, copy)
    exe = copy

    # No space; and every way the copying can end, from a stand-in for the setup exe
    free = 99999999
    licence = root / 'licenses/LICENSE'
    stub = work / 'stub.cmd'
    common = f'--install "{stub}" --folder "{work / "new"}" --licence "{licence}" --pc-check "{root / "app/MokPcCheck.exe"}" --space {free}'
    for code, words in ((4, 'not enough disk space'), (3, 'contains other files'), (7, 'still running'), (8, 'Not every file'), (1, 'code 1')):
        stub.write_text(f'@exit /b {code}\n')
        window(f'5_copy_code_{code}', common, f'''
press Install now, choose my copy later
wait page licence
press I AGREE
wait page folder
press NEXT
wait text Not much space
shot plain_3_space_question
press Go back
expect page folder
press NEXT
wait text Not much space
press Continue
wait page renderers
patience 90
wait focus NEXT
shot plain_4_renderers
press NEXT
wait page addons
shot plain_5_addons
press INSTALL
wait page failed
expect text {words}
shot plain_9_code_{code}
press Back
expect page folder
''')
    stub.write_text('@exit /b 0\n')
    window('6_later', common, '''
press Install now, choose my copy later
press I AGREE
press NEXT
wait text Not much space
press Continue
wait page renderers
patience 90
wait focus NEXT
press NEXT
press INSTALL
wait page done
shot plain_8_installed
press BUILD NOW
expect page disc
shot plain_1_build_now
''')
    # From the Start menu, in the installed folder
    exe = root / 'MokSetup.exe'
    window('7_error', f'--source "{a.elf}"', '''
wait text only the program of the game
shot plain_1_repair
press BUILD
wait page failed
expect text A piece could not be compiled
expect text Free some memory
shot plain_9_error
lose
press Another copy
expect page disc
''', {'MOK_TEST_BUILD': 'error'})
    window('7_lost_device', f'--source "{a.iso}"', '''
wait focus BUILD
shot game_1_repair
lose
wait look
key up
key down
shot game_1_repair_after
''')
    window('7_slow', common, '''
disc {iso}
wait text Looking
shot plain_1_disc_waiting
press NEXT
smooth 0.5
wait page licence
press I AGREE
press NEXT
wait text Not much space
press Continue
wait page renderers
press NEXT
wait page addons
smooth 0.5
''', {'MOK_TEST_SLOW': '8'})
    if a.real_build:
        window('8_real_build', f'--source "{a.iso}"', '''
wait focus BUILD
press BUILD
patience 1500
wait text Step 4 of 6
smooth 1.0
wait text %
shot game_7_real_building
press Stop
press Stop
wait page failed
expect text Stopped
smooth 1.0
''', {'MOK_TEST_ENGINE': ''}, seconds=3600)

    # Pictures of the pages at other sizes
    pages = '''
{disc}
shot {n}_1
{next}
wait page licence
shot {n}_2
press I AGREE
shot {n}_3
press NEXT
wait text Not much space
shot {n}_3q
press Continue
wait page renderers
patience 90
wait focus NEXT
shot {n}_4
press NEXT
shot {n}_5
press Untick all
key down 5
shot {n}_5b
press INSTALL
wait page done
shot {n}_8
'''
    for name, size, scale in (('200', '760 700', '2'), ('150', '760 700', '1.5'), ('small', '640 560', '1'), ('small200', '683 384', '2'), ('large', '1900 1000', '1')):
        for look, disc, go in (('plain', '', 'press Install now, choose my copy later'), ('game', 'disc {iso}\nwait focus NEXT', 'press NEXT')):
            exe = copy
            text = pages.replace('{n}', f'{look}_{name}').replace('{disc}', disc).replace('{next}', go)
            if look == 'game':  # the stand-in setup installs nothing, so there is nothing to build with
                text = text.replace('wait page done', 'wait page failed')
            window(f'9_{look}_{name}', common, text, size=size, scale=scale)

    # Without Direct3D 11: the pages of before
    if wanted('a_fallback'):
        off = {'MOK_TEST_NO_D3D11': '1'}
        for what, command, kind, title in (('setup', f'{setup} /D={root}', '#32770', 'Mark of Kri (PC port)'), ('build', f'"{root / "MokSetup.exe"}"', 'MokSetup', 'Mark of Kri'),
                                           ('uninstaller', f'"{root / "uninstall.exe"}" _?={root}', '#32770', 'Mark of Kri (PC port)')):
            seen = []
            desk.run(command, off, 60, lambda: seen.extend(x for x in desk.windows() if x[0] == kind and title in x[1]) or bool(seen))
            check(bool(seen), f'without Direct3D 11 the {what} shows its plain window: {seen[:1]}')
            time.sleep(1)

    # The plain window, driven as test_install.py does it, up to an answer of the real engine
    if wanted('b_plain_window'):
        sys.path.insert(0, str(HERE.parent))
        import setup_window as sw
        v = sw.Window(root / 'MokSetup.exe', env=env)
        v.type(sw.PATH, str(work / 'wrong.iso')), v.press(sw.BUILD)
        v.wait(lambda: v.text(sw.BUILD) == 'Try again', 60)
        check(v.text(sw.BUILD) == 'Try again' and v.text(sw.TEXT) != '', f'the plain window: {v.text(sw.STEP)}: {v.text(sw.TEXT)}')
        check(v.close() == 0, 'the plain window closes')

    # Removing: the question about the saves, "Keep them", then really
    mc = root / 'data/original/mc0'
    mc.mkdir(parents=True, exist_ok=True)
    (mc / 'save').write_text('stand-in for a save')
    (root / 'app').mkdir(exist_ok=True)
    (root / 'app/launcher.ini').write_text(f'iso_path={a.iso}\n', encoding='utf-8')
    removal = f'"{root / "uninstall.exe"}"'

    def gone():
        end = time.time() + 60
        while time.time() < end and ((root / 'uninstall.exe').exists() or registered()):
            time.sleep(0.2)
        time.sleep(1)
        return not (root / 'uninstall.exe').exists() and not registered()
    play_removal(removal, 'b_remove_cancel', '''
wait page remove
key esc
wait closed
''')
    check((root / 'uninstall.exe').is_file() or bool(a.only), 'cancelled: still installed')
    play_removal(removal, 'c_remove', '''
wait page remove
wait look
shot game_a_remove
press Also delete my saved games (cannot be undone)
press REMOVE
wait text Delete all saved games?
shot game_a_remove_question
key esc
expect page remove
press Also delete my saved games (cannot be undone)
patience 90
press REMOVE
wait page removed
shot game_a_removed
key enter
wait closed
''')
    if wanted('c_remove'):
        check(gone() and (mc / 'save').is_file() and (root / 'app/launcher.ini').is_file(), 'removed; the save and the settings are kept')
        check(subprocess.run(f'{setup} /S /D={root}', env=env, timeout=900).returncode == 0, 'installed again without a window')
        (root / 'app/launcher.ini').unlink()
    play_removal(removal, 'd_remove_all', '''
input mouse
wait page remove
shot plain_a_remove
press Also delete my saved games (cannot be undone)
press Also delete my settings and mods
press Also delete the crash reports
press REMOVE
press Delete
patience 90
wait page removed
press CLOSE
wait closed
''')
    if wanted('d_remove_all'):
        check(gone() and not root.exists(), 'removed with everything: ' + (', '.join(str(p) for p in root.rglob('*'))[:500] if root.exists() else 'nothing is left'))


    # Without a window, as the other tests and winget-like tools use it
    if wanted('e_silent'):
        desk.seen.clear()
        silent = work / 'Silent port'
        for code, folder, more in ((3, other, ''), (10, silent, '/RENDERERS=nonsense'), (9, silent, '/ADDONS=nonsense'), (0, silent, '/RENDERERS=d3d11 /ADDONS=hdr /DESKTOPSHORTCUT')):
            got = desk.run(f'{setup} /S {more} /D={folder}', {}, 900)
            check(got == code, f'/S {more}: code {got}, expected {code}')
        ticked = {k for k, v in settings(silent).items() if k.startswith('addon.') and v != '0'}
        check(ticked == {'addon.hdr'} and 'set=d3d11' in (silent / 'setup.ini').read_text(encoding='utf-16' if (silent / 'setup.ini').read_bytes()[:2] == b'\xff\xfe' else 'utf-8'), f'/ADDONS and /RENDERERS were followed: {ticked}')
        check(desk.run(setup, {'MOK_TEST_WINDOW': ''}, 60) == 2, 'without /S and MOK_TEST_WINDOW a test start ends at once with code 2')
        desk.run(f'"{silent / "uninstall.exe"}" /S /DELETESAVES /DELETESETTINGS /DELETEREPORTS', {}, 60)
        end = time.time() + 60
        while time.time() < end and silent.exists():
            time.sleep(0.2)
        check(not silent.exists() and not registered(), 'uninstall.exe /S with all switches leaves nothing')
        check(all(kind == '#32770' and not title for kind, title in desk.seen), f'no window but the small box NSIS itself shows while it unpacks: {desk.seen}')


def play_removal(command, name, text):
    # The uninstaller goes on from a copy of itself, so its own exit code comes too early.
    if not wanted(name):
        return
    file = script(name, text)
    desk.seen.clear()
    desk.run(command, {'MOK_TEST_SETUP': f'--script "{file}" --size 760 700'}, 60)
    log, end = Path(f'{file}.log'), time.time() + 240
    while time.time() < end and not (log.is_file() and ' failed' in log.read_text(encoding='utf-8')[-12:]):
        time.sleep(0.2)
    judged(name, file, 0)
    check(not desk.seen, f'{name}: no window of NSIS or anything else at any time: {desk.seen}')


if __name__ == '__main__':
    if '--json' in sys.argv:
        stand_in()
        sys.exit()
    import argparse
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    for name in ('--setup', '--iso', '--elf', '--work'):
        p.add_argument(name, type=lambda x: Path(x).resolve(), required=True)
    p.add_argument('--only', default='')
    p.add_argument('--real-build', action='store_true')
    a = p.parse_args()
    work, exe = a.work, None
    shots, menu = work / 'shots', work / 'desktop'
    for d in (shots, menu, work / 'tmp'):
        d.mkdir(parents=True, exist_ok=bool(a.only))
    env = {**os.environ, 'MOK_TEST_DESKTOP': str(menu), 'MOK_TEST_WINDOW': '1', 'MOK_TEST_JOBS': '2', 'TEMP': str(work / 'tmp'), 'TMP': str(work / 'tmp')}
    desk = Desktop()
    before = [(f.stat().st_size, f.stat().st_mtime_ns) for f in (a.iso, a.elf)]
    main()
    check(before == [(f.stat().st_size, f.stat().st_mtime_ns) for f in (a.iso, a.elf)], 'the copy of the game was not changed')
    print(f'\n{len(failed)} failed' + ''.join('\n  ' + f for f in failed))
    sys.exit(bool(failed))
