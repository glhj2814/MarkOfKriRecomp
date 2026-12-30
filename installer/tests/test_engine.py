#!/usr/bin/env python3
"""Tests of the installer that need no game, no compiler and no network:  python installer/tests/test_engine.py

The disc images are made here, with invented contents. To test the paths behind the hash check, byog.py's expected
hashes are replaced by those of the invented files, in memory only.
"""
import hashlib
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent / 'engine'), str(HERE.parent / 'gamekit'), str(HERE.parent)]
sys.dont_write_bytecode = True
import build_installer
import mokbuild

REPO = HERE.parents[1]
SECTOR = 2048
FAKE_ELF = b'\x7fELF' + b'invented program' * 500


def make_iso(files, cut=None):
    """A minimal ISO 9660 image: volume descriptor, root directory, files."""
    def record(name, sector, size, directory=False):
        entry = bytearray(33 + len(name) + (len(name) + 1) % 2)
        entry[0] = len(entry)
        entry[2:6], entry[6:10] = sector.to_bytes(4, 'little'), sector.to_bytes(4, 'big')
        entry[10:14], entry[14:18] = size.to_bytes(4, 'little'), size.to_bytes(4, 'big')
        entry[25], entry[32] = 2 if directory else 0, len(name)
        entry[33:33 + len(name)] = name
        return bytes(entry)
    root, body, sector = record(b'\0', 18, SECTOR, True) + record(b'\1', 18, SECTOR, True), b'', 19
    for name, data in files.items():
        root += record(name.encode() + b';1', sector, len(data))
        padded = data + bytes(-len(data) % SECTOR)
        body, sector = body + padded, sector + len(padded) // SECTOR
    volume = bytearray(SECTOR)
    volume[:6] = b'\x01CD001'
    volume[156:190] = record(b'\0', 18, SECTOR, True)
    end = bytearray(SECTOR)
    end[:6] = b'\xffCD001'
    image = bytes(16 * SECTOR) + bytes(volume) + bytes(end) + root.ljust(SECTOR, b'\0') + body
    return image[:cut] if cut else image


class Case(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp(prefix='mok Tést 日本 '))
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.root = self.dir / 'install'
        (self.root / 'app').mkdir(parents=True)
        for name in build_installer.runner_sets():
            folder = self.root / 'kit/runner' / name
            folder.mkdir(parents=True)
            (folder / 'ps2EntryRunner.exe').write_bytes(b'MZ stand-in ' + name.encode())
            (folder / 'ps2EntryRunner.renderers').write_text(name.replace('+', ',') + '\n')
        for n in ('tools/byog/byog.py',):
            source = next(p for p in (REPO / n, REPO / 'audits/alpha_patches/v2_check/export_6' / n) if p.is_file())
            target = self.root / 'kit' / n
            target.parent.mkdir(parents=True)
            shutil.copyfile(source, target)
        self.payload()
        sys.modules.pop('byog', None)
        self.byog = mokbuild.load_byog(self.root / 'kit')

    def payload(self):
        files = {p.relative_to(self.root).as_posix(): [p.stat().st_size, hashlib.sha256(p.read_bytes()).hexdigest()]
                 for p in (self.root / 'kit').rglob('*') if p.is_file()}
        (self.root / 'payload.json').write_text(json.dumps({'kit_id': 'k1', 'files': files}), encoding='utf-8')

    def expect_fake(self, image=b''):
        self.byog.ELF_SHA256 = hashlib.sha256(FAKE_ELF).hexdigest()
        self.byog.ISO_SHA256 = hashlib.sha256(image).hexdigest()

    def file(self, name, data):
        path = self.dir / name
        path.write_bytes(data)
        return path

    def run_engine(self, *args):
        """(exit code, events)"""
        out = io.StringIO()
        with redirect_stdout(out), redirect_stderr(io.StringIO()), mock.patch.object(mokbuild, 'load_byog', return_value=self.byog):
            code = mokbuild.main([*map(str, args), '--root', str(self.root), '--json'])
        return code, [json.loads(line) for line in out.getvalue().splitlines()]

    def tree(self):
        return sorted(p.relative_to(self.root).as_posix() for p in self.root.rglob('*') if p.is_file())


class SourceTests(Case):
    def refused(self, data, part, name='x.iso'):
        code, events = self.run_engine('check', '--source', self.file(name, data))
        self.assertEqual(code, 3)
        self.assertEqual(events[-1]['event'], 'error')
        self.assertIn(part, events[-1]['text'])

    def test_good_iso(self):
        image = make_iso({'SYSTEM.CNF': b'x', 'SCUS_971.40': FAKE_ELF})
        self.expect_fake(image)
        code, events = self.run_engine('check', '--source', self.file('Mark of Kri é.iso', image))
        self.assertEqual((code, events[-1]), (0, {'event': 'done', 'playable': True}))
        self.assertFalse([e for e in events if e['event'] == 'warning'])

    def test_other_dump_is_only_a_warning(self):
        self.expect_fake()
        code, events = self.run_engine('check', '--source', self.file('a.iso', make_iso({'SCUS_971.40': FAKE_ELF})))
        self.assertEqual(code, 0)
        self.assertEqual(len([e for e in events if e['event'] == 'warning']), 1)

    def test_elf_alone_builds_but_is_not_playable(self):
        self.expect_fake()
        code, events = self.run_engine('check', '--source', self.file('SCUS_971.40', FAKE_ELF))
        self.assertEqual((code, events[-1]['playable']), (0, False))
        self.assertIn('not to play', events[0]['text'])

    def test_wrong_files(self):
        self.refused(make_iso({'SCES_514.28': b'x'}), 'SCES_514.28')
        self.refused(make_iso({'README.TXT': b'x'}), 'not a PlayStation 2')
        self.refused(make_iso({'SCUS_971.40': FAKE_ELF}), 'patched or damaged')
        self.refused(make_iso({'SCUS_971.40': FAKE_ELF}, cut=20 * SECTOR), 'too early')
        self.refused(b'\x7fELF other program', 'not the unmodified')
        self.refused(b'', 'plain 2048')
        self.refused(b'\0' + b'\xff' * 10 + b'\0' + bytes(4000), 'raw .bin')
        for magic, word in ((b'MComprHD', '.chd'), (b'CISO', '.cso'), (b'PK\x03\x04', '.zip'), (b"7z\xbc\xaf'\x1c", '.7z'), (b'Rar!\x1a', '.rar')):
            self.refused(magic + bytes(99), word)

    def test_missing_and_folder(self):
        self.assertEqual(self.run_engine('check', '--source', self.dir / 'none.iso')[0], 3)
        self.assertEqual(self.run_engine('check', '--source', self.dir)[0], 3)


class BuildTests(Case):
    def setUp(self):
        super().setUp()
        self.expect_fake()
        self.elf = self.file('SCUS_971.40', FAKE_ELF)

    def test_dry_run_writes_nothing(self):
        before = self.tree()
        code, events = self.run_engine('build', '--source', self.elf, '--dry-run')
        self.assertEqual(code, 0)
        self.assertTrue([e for e in events if e['event'] == 'plan'])
        self.assertEqual(self.tree(), before)

    def test_damaged_kit(self):
        (self.root / 'kit/tools/byog/byog.py').write_text('changed')
        self.assertEqual(self.run_engine('build', '--source', self.elf, '--dry-run')[0], 5)
        (self.root / 'payload.json').write_text('{')
        self.assertEqual(self.run_engine('build', '--source', self.elf, '--dry-run')[0], 5)

    def test_disk_space(self):
        with mock.patch.object(shutil, 'disk_usage', return_value=mock.Mock(free=10 << 20)):
            code, events = self.run_engine('build', '--source', self.elf)
        self.assertEqual(code, 4)
        self.assertIn('MB are free', events[-1]['text'])

    def test_missing_tool_and_log(self):
        code, events = self.run_engine('build', '--source', self.elf)
        self.assertEqual(code, 5)
        self.assertIn('ps2_recomp.exe', events[-1]['text'])
        self.assertIn('ps2_recomp.exe', Path(events[-1]['log']).read_text(encoding='utf-8'))
        self.assertFalse((self.root / 'build.lock').exists())

    def test_second_build_is_refused(self):
        with mokbuild.single_build(self.root):
            self.assertEqual(self.run_engine('build', '--source', self.elf)[0], 9)

    def test_saves_are_never_touched(self):
        """The memory card folder and its marker stay as they are; a missing marker is not made."""
        original = self.root / 'data/original'
        (original / 'mc0/BASCUS').mkdir(parents=True)
        (original / 'mc0/BASCUS/save').write_bytes(b'save')
        (original / 'mc0.formatted').write_bytes(b'marker')
        (original / 'mc1').mkdir()
        (original / 'SCUS_971.40').write_bytes(b'another file')
        self.run_engine('build', '--source', self.elf)
        self.run_engine('clean')
        self.assertEqual((original / 'mc0/BASCUS/save').read_bytes(), b'save')
        self.assertEqual((original / 'mc0.formatted').read_bytes(), b'marker')
        self.assertFalse((original / 'mc1.formatted').exists())
        self.assertEqual((original / 'SCUS_971.40').read_bytes(), FAKE_ELF)
        self.assertEqual((original / 'SCUS_971.40.bak').read_bytes(), b'another file')

    def test_launcher_ini(self):
        builder = mokbuild.Builder(self.root, mock.Mock())
        ini = self.root / 'app/launcher.ini'
        builder.write_launcher_ini(None)
        self.assertIn('game_dir=../data\niso_path=\n', ini.read_text(encoding='utf-8'))
        iso = self.file('日本.iso', b'x')
        ini.write_text('keep_open=1\niso_path=\nother=2\n', encoding='utf-8')
        builder.write_launcher_ini(iso)
        self.assertEqual(ini.read_text(encoding='utf-8'), f'keep_open=1\niso_path={iso}\nother=2\n')
        builder.write_launcher_ini(self.elf)  # the player's choice stays while the file exists
        self.assertIn(str(iso), ini.read_text(encoding='utf-8'))

    def test_number_of_compilers_follows_the_processors_allowed(self):
        # Only one processor is asked for. A job object with a limit of its own (a queue that runs this test) silently keeps its
        # limit instead, so the wanted number is what Windows says afterwards; in both cases it is less than the whole PC.
        code = f'import sys; sys.path.insert(0, {str(HERE.parent / "engine")!r}); import ctypes, mokbuild; ' \
               'k = ctypes.windll.kernel32; mask, system = ctypes.c_size_t(), ctypes.c_size_t(); ' \
               'read = lambda: k.GetProcessAffinityMask(ctypes.c_void_p(-1), ctypes.byref(mask), ctypes.byref(system)); read(); ' \
               'one = mask.value & -mask.value; ' \
               'assert k.SetProcessAffinityMask(ctypes.c_void_p(-1), ctypes.c_size_t(one)); read(); ' \
               'print(mokbuild.usable_processors(), mask.value.bit_count(), system.value.bit_count())'
        got = subprocess.run([sys.executable, '-B', '-c', code], stdout=subprocess.PIPE, text=True).stdout.split()
        self.assertEqual(len(got), 3)
        usable, allowed, all_of_them = map(int, got)
        self.assertEqual(usable, allowed)
        if all_of_them > 1:
            self.assertLess(usable, all_of_them)

    def test_a_scanner_that_holds_a_new_file(self):
        folder = self.dir / 'new'
        folder.mkdir()
        (folder / 'a.cpp').write_text('x')
        held = open(folder / 'a.cpp', 'rb')  # Python does not share it for deleting, like many scanners
        with self.assertRaises(PermissionError):
            mokbuild.replace(folder, self.dir / 'done', 0)
        threading.Timer(1, held.close).start()
        mokbuild.replace(folder, self.dir / 'done')
        self.assertTrue((self.dir / 'done/a.cpp').is_file())

    def test_resume_skips_finished_pieces(self):
        builder = mokbuild.Builder(self.root, mock.Mock(jobs=2))
        src, obj = builder.work / 'src', builder.work / 'obj'
        src.mkdir(parents=True), obj.mkdir()
        (self.root / 'kit/llvm/bin').mkdir(parents=True)
        (self.root / 'kit/llvm/bin/clang.exe').write_bytes(b'')
        sources = []
        for n in 'abc':
            (src / f'{n}.cpp').write_text(n)
            sources.append((1, src / f'{n}.cpp'))
        (obj / 'a.obj').write_bytes(b'')
        ran = []

        def run(command, cwd, what):
            ran.append(what)
            if 'c.cpp' in what:
                raise mokbuild.BuildError(6, 'failed')
            (cwd / command[-1]).write_bytes(b'obj')
        with mock.patch.object(builder.runner, 'run', run), mock.patch.object(mokbuild, 'OUT', mock.Mock()):
            with self.assertRaises(mokbuild.BuildError):
                builder.compile(sources)
        self.assertNotIn('Compiling a.cpp', ran)
        self.assertFalse((obj / 'c.obj').exists())

    def test_stop_and_failure_messages(self):
        runner = mokbuild.Runner()
        with mock.patch.object(mokbuild, 'OUT', mock.Mock()):
            with self.assertRaises(mokbuild.BuildError) as failed:
                runner.run([sys.executable, '-c', 'print("out of memory"); raise SystemExit(3)'], self.dir, 'Test')
            self.assertIn('ran out of memory', failed.exception.hint)
            runner.stop()
            with self.assertRaises(mokbuild.BuildError):
                runner.run([sys.executable, '-c', ''], self.dir, 'Test')


@unittest.skipUnless(os.name == 'nt', 'needs Windows')
class ShortcutTests(Case):
    """On a throwaway folder in place of the desktop."""

    def setUp(self):
        super().setUp()
        self.expect_fake()
        self.elf = self.file('SCUS_971.40', FAKE_ELF)
        self.desktop = self.dir / 'desktop'
        self.desktop.mkdir()
        (self.root / 'app/MarkOfKriLauncher.exe').write_bytes(b'')
        patch = mock.patch.dict(os.environ, MOK_TEST_DESKTOP=str(self.desktop))
        patch.start()
        self.addCleanup(patch.stop)

    def build(self, *args, works=True):
        result = mokbuild.Source() if works else mokbuild.BuildError(6, 'failed')
        with mock.patch.object(mokbuild.Builder, 'build', side_effect=[result]):
            self.assertEqual(self.run_engine('build', '--source', self.elf, *args)[0], 0 if works else 6)
        return sorted(p.name for p in self.desktop.iterdir())

    def test_only_after_a_good_build_and_the_choice_is_kept(self):
        self.assertEqual(self.build(), [])
        self.assertEqual(self.build('--shortcut', 'yes', works=False), [])
        self.assertEqual(self.build(), ['Mark of Kri.lnk'])  # a later build, started without the choice
        with mokbuild.ShellLink() as link:
            self.assertEqual(link.target(self.desktop / 'Mark of Kri.lnk'), self.root / 'app/MarkOfKriLauncher.exe')

    def test_no(self):
        self.build('--shortcut', 'yes', works=False)
        self.assertEqual(self.build('--shortcut', 'no'), [])
        self.assertEqual(self.build(), [])

    def test_no_second_one_and_a_deleted_one_stays_deleted(self):
        self.build('--shortcut', 'yes')
        self.assertEqual(self.build('--shortcut', 'yes'), ['Mark of Kri.lnk'])
        self.assertEqual(self.build(), ['Mark of Kri.lnk'])
        (self.desktop / 'Mark of Kri.lnk').unlink()
        self.assertEqual(self.build(), [])
        self.assertEqual(self.build('--shortcut', 'no'), [])
        self.assertEqual(self.build('--shortcut', 'yes'), ['Mark of Kri.lnk'])  # asked for again

    def test_the_wish_of_a_silent_install(self):
        (self.root / 'setup.ini').write_text('[desktop_shortcut]\nstate=wanted\n')  # as NSIS writes it
        self.assertEqual(self.build(), ['Mark of Kri.lnk'])

    def test_a_later_build_renews_only_our_own_old_icon(self):
        path, look = self.desktop / 'Mark of Kri.lnk', self.root / 'data/original/look'
        look.mkdir(parents=True, exist_ok=True)
        new, own = look / 'MarkOfKri_emblem.ico', self.dir / 'mine.ico'
        self.build('--shortcut', 'yes')
        for f in (new, own, look / 'MarkOfKri.ico', self.root / 'MarkOfKri.ico'):
            f.write_bytes(b'x')
        for before, after in ((look / 'MarkOfKri.ico', new), (self.root / 'MarkOfKri.ico', new), (new, new), (own, own)):
            with mokbuild.ShellLink() as link:
                link.save(path, self.root / 'app/MarkOfKriLauncher.exe', self.root / 'app', before, 'text')
            self.assertEqual(self.build(), ['Mark of Kri.lnk'])
            with mokbuild.ShellLink() as link:
                self.assertEqual(link.target(path), self.root / 'app/MarkOfKriLauncher.exe')
                self.assertEqual(link.icon()[0], after)

    def test_uninstall_removes_only_its_own(self):
        other = self.dir / 'another.exe'
        other.write_bytes(b'')
        foreign = self.desktop / 'Mark of Kri.lnk'
        with mokbuild.ShellLink() as link:
            link.save(foreign, other, self.dir, other, '')
        self.assertEqual(self.build('--shortcut', 'yes'), ['Mark of Kri (2).lnk', 'Mark of Kri.lnk'])
        self.run_engine('unshortcut')
        self.assertEqual([p.name for p in self.desktop.iterdir()], ['Mark of Kri.lnk'])

    def test_a_problem_is_only_a_warning(self):
        shutil.rmtree(self.desktop)
        with mock.patch.object(mokbuild.Builder, 'build', side_effect=[mokbuild.Source()]):
            code, events = self.run_engine('build', '--source', self.elf, '--shortcut', 'yes')
        self.assertEqual((code, events[-1]['event']), (0, 'done'))
        self.assertTrue([e for e in events if e['event'] == 'warning'])


def pc_answer(best='vulkan', unusable=()):
    """What MokPcCheck.exe --format ini writes."""
    text = f'[pc]\r\nrecommended={best}\r\nreason=Because.\r\nnotes=\r\n'
    for name, label in (('vulkan', 'Vulkan'), ('d3d11', 'Direct3D 11'), ('cpu', 'Processor only')):
        text += f'[{name}]\r\nlabel={label}\r\nusable={int(name not in unusable)}\r\nreason=Reason of {name}.\r\n'
    return text


class RendererTests(Case):
    def renderer(self, *args, answer=None, code=0):
        """(set, first) in setup.ini after the command; the exe and its note must belong to that set."""
        if answer is not None:
            args = (*args, '--check', self.file('pc.ini', answer.encode()))
        got, self.events = self.run_engine('renderer', *args)
        self.assertEqual(got, code, self.events)
        values = mokbuild.read_ini(self.root / 'setup.ini').get('renderers', {})
        if values:
            name = values['set'].replace(',', '+')
            self.assertEqual((self.root / 'app/ps2EntryRunner.exe').read_bytes(), b'MZ stand-in ' + name.encode())
            self.assertEqual((self.root / 'app/ps2EntryRunner.renderers').read_text().strip(), values['set'])
        self.assertFalse([n for n in self.tree() if n.endswith(('.tmp', 'build.lock'))])
        return values.get('set'), values.get('first')

    def settings(self, text):
        (self.root / 'data').mkdir(exist_ok=True)
        (self.root / 'data/pc_settings.ini').write_bytes(text)

    def warned(self):
        return [e['text'] for e in self.events if e['event'] == 'warning']

    def test_every_choice(self):
        for text, want in (('vulkan', ('vulkan', 'vulkan')), ('d3d11', ('d3d11', 'd3d11')), ('cpu', ('cpu', 'cpu')),
                           ('d3d11,vulkan', ('vulkan,d3d11', 'vulkan')), ('VULKAN, d3d11', ('vulkan,d3d11', 'vulkan'))):
            self.assertEqual(self.renderer('--set', text), want)
        self.assertEqual(self.renderer('--set', 'vulkan,d3d11', answer=pc_answer('d3d11', ['vulkan'])), ('vulkan,d3d11', 'd3d11'))
        self.assertIn('cannot run it: Reason of vulkan.', self.warned()[0])

    def test_auto_follows_the_check(self):
        for best in ('vulkan', 'd3d11', 'cpu'):
            self.assertEqual(self.renderer('--set', 'auto', answer=pc_answer(best)), (best, best))

    def test_a_failed_check_never_stops_it(self):
        for answer in (None, '', 'nonsense', pc_answer('something new'), pc_answer('')):  # None: MokPcCheck.exe is missing
            self.assertEqual(self.renderer('--set', 'auto', answer=answer), ('d3d11', 'd3d11'))
        self.file('install/app/MokPcCheck.exe', b'not a program')
        self.assertEqual(self.renderer('--set', 'auto'), ('d3d11', 'd3d11'))
        with mock.patch.object(subprocess, 'run', side_effect=subprocess.TimeoutExpired('x', 70)):
            self.assertEqual(self.renderer('--set', 'auto'), ('d3d11', 'd3d11'))

    def test_an_update_keeps_the_choice(self):
        self.renderer('--set', 'd3d11')
        self.assertEqual(self.renderer(answer=pc_answer('vulkan')), ('d3d11', 'd3d11'))
        self.renderer('--set', 'cpu')
        self.assertEqual(self.renderer(answer=pc_answer('vulkan')), ('cpu', 'cpu'))

    def test_an_install_from_before_the_choice(self):
        """It had both; the one its settings name stays, beside the recommended one."""
        for text, best, unusable, want in ((b'renderer=opengl\r\n', 'vulkan', (), 'vulkan,d3d11'), (b'\xef\xbb\xbf# x\nrenderer = Vulkan\n', 'vulkan', (), 'vulkan'),
                                           (b'renderer=vulkan\n', 'd3d11', ('vulkan',), 'd3d11'), (b'renderer=vulkan\n', '', (), 'vulkan,d3d11'),
                                           (b'display.vsync=1\n', 'vulkan', (), 'vulkan'), (b'renderer=other\n', 'd3d11', (), 'd3d11')):
            (self.root / 'setup.ini').unlink(missing_ok=True)
            self.settings(text)
            self.assertEqual(self.renderer(answer=pc_answer(best, unusable))[0], want, text)
            self.assertEqual((self.root / 'data/pc_settings.ini').read_bytes(), text)

    def test_unknown_names_change_nothing(self):
        self.renderer('--set', 'vulkan')
        before = (self.root / 'setup.ini').read_bytes()
        for text in ('d3d12', 'vulkan,metal', 'cpu,vulkan', ',', 'vulkan+d3d11'):
            self.renderer('--set', text, code=10)
        self.assertEqual((self.root / 'setup.ini').read_bytes(), before)

    def test_setup_ini_keeps_its_other_parts(self):
        ini = self.root / 'setup.ini'
        ini.write_text('[desktop_shortcut]\nstate=made\npath=C:\\x y.lnk\n[later]\nkey=a=b\n')  # as NSIS writes a new one
        self.renderer('--set', 'vulkan')
        self.assertEqual(mokbuild.read_ini(ini), {'desktop_shortcut': {'state': 'made', 'path': 'C:\\x y.lnk'}, 'later': {'key': 'a=b'},
                                                  'renderers': {'set': 'vulkan', 'first': 'vulkan'}})
        shortcut = mokbuild.Shortcut(self.root)
        self.assertEqual((shortcut.state, shortcut.path), ('made', 'C:\\x y.lnk'))
        shortcut.store('no')
        self.assertEqual(mokbuild.read_ini(ini)['renderers'], {'set': 'vulkan', 'first': 'vulkan'})

    def test_damaged_or_missing_build(self):
        self.renderer('--set', 'd3d11')
        (self.root / 'kit/runner/vulkan/ps2EntryRunner.exe').write_bytes(b'other')
        self.assertEqual(self.renderer('--set', 'vulkan', code=5), ('d3d11', 'd3d11'))
        shutil.rmtree(self.root / 'kit/runner/cpu')
        self.assertEqual(self.renderer('--set', 'cpu', code=5), ('d3d11', 'd3d11'))

    def test_the_game_is_running(self):
        import ctypes
        self.renderer('--set', 'd3d11')
        kernel = ctypes.WinDLL('kernel32')
        kernel.CreateFileW.restype = ctypes.c_void_p
        handle = ctypes.c_void_p(kernel.CreateFileW(str(self.root / 'app/ps2EntryRunner.exe'), 0x80000000, 1, None, 3, 0, None))
        try:
            self.assertEqual(self.renderer('--set', 'vulkan', code=7), ('d3d11', 'd3d11'))
        finally:
            kernel.CloseHandle(handle)
        self.assertEqual(self.renderer('--set', 'vulkan'), ('vulkan', 'vulkan'))

    def test_build_and_verify_put_a_missing_one_back(self):
        self.expect_fake()
        elf = self.file('SCUS_971.40', FAKE_ELF)
        self.renderer('--set', 'vulkan')
        self.assertEqual(self.run_engine('verify')[0], 0)
        (self.root / 'app/ps2EntryRunner.exe').write_bytes(b'damaged')
        self.assertEqual(self.run_engine('verify')[0], 5)
        self.assertEqual(self.run_engine('build', '--source', elf)[0], 5)  # there is no compiler here, but that comes later
        self.assertEqual((self.root / 'app/ps2EntryRunner.exe').read_bytes(), b'MZ stand-in vulkan')
        self.assertEqual(self.run_engine('verify')[0], 0)


class PackageTests(unittest.TestCase):
    def test_every_set_of_renderers_is_needed(self):
        self.assertEqual(build_installer.runner_sets(), ['cpu', 'vulkan', 'd3d11', 'vulkan+d3d11'])
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            for name in build_installer.runner_sets():
                self.assertRaisesRegex(build_installer.PackageError, 'is missing', build_installer.check_runners, folder)
                (folder / name).mkdir()
                (folder / name / 'ps2EntryRunner.exe').write_bytes(b'x')
                (folder / name / 'ps2EntryRunner.renderers').write_text(name.replace('+', ',') + '\n')
            self.assertEqual(len(build_installer.check_runners(folder)), 4)
            (folder / 'd3d11/ps2EntryRunner.renderers').write_text('vulkan,d3d11')
            self.assertRaisesRegex(build_installer.PackageError, 'other renderers', build_installer.check_runners, folder)

    def test_another_renderer_does_not_rebuild_the_game(self):
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            kits = []
            for name, text in (('kit/a.h', '1'), ('kit/runner/cpu/ps2EntryRunner.exe', '1'), ('kit/runner/cpu/ps2EntryRunner.exe', '2'), ('kit/a.h', '2')):
                (folder / name).parent.mkdir(parents=True, exist_ok=True)
                (folder / 'app').mkdir(exist_ok=True)
                (folder / name).write_text(text)
                kits.append(build_installer.write_payload(folder, '1.0.0')[1])
                (folder / 'payload.json').unlink()
            self.assertEqual(kits[0], kits[1])
            self.assertEqual(kits[1], kits[2])
            self.assertNotEqual(kits[2], kits[3])

    def test_game_content_is_found(self):
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            (folder / 'ok.txt').write_text('Start SCUS_971.40 from your disc')
            self.assertEqual(build_installer.scan(folder), [])
            bad = {'a.bin': b'\x7fELF..', 'SCUS_971.40': b'x', 'b.cpp': b'void f_0x2e37a8(uint8_t* rdram) { ctx->pc = 0x2e3918u; }',
                   'mok_game.dll': b'x', 'c.iso': b'x', 'mc0.formatted': b'', 'd.inc': b'struct VuBlk\n'}
            for name, data in bad.items():
                (folder / name).write_bytes(data)
            self.assertEqual({Path(n).name for n, _ in build_installer.scan(folder)}, set(bad))

    def test_names_of_this_pc_are_found(self):
        with tempfile.TemporaryDirectory() as folder:
            (Path(folder) / 'a.exe').write_bytes('x C:/Users/somebody/x'.encode('utf-16-le'))
            self.assertEqual(len(build_installer.scan(folder, ['somebody'])), 1)


if __name__ == '__main__':
    unittest.main()
