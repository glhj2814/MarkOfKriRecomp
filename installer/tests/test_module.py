#!/usr/bin/env python3
"""Checks that a DLL made by the installer's compiler works with an exe made by Visual Studio. No game file is used.

usage: python test_module.py --repo <clean copy> --llvm <folder with bin/clang.exe> --vcvars <vcvars64.bat> --work <new folder>
"""
import argparse
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent / 'engine'), str(HERE.parent / 'gamekit')]
sys.dont_write_bytecode = True
import make_kit
import mokbuild

p = argparse.ArgumentParser()
for name in ('repo', 'llvm', 'vcvars', 'work'):
    p.add_argument('--' + name, type=Path, required=True)
a = p.parse_args()
work, a.llvm = a.work.resolve(), a.llvm.resolve()
work.mkdir(parents=True)
make_kit.make(a.repo.resolve(), work / 'kit')
new, src = work / 'new', work / 'src'
for d in (new / 'table', new / 'generated', new / 'include', src):
    d.mkdir(parents=True)
(new / 'include/ps2_recompiled_functions.h').write_text(
    ''.join(f'void {n}(uint8_t *, R5900Context *, PS2Runtime *);\n' for n in ('fake_throw', 'fake_big_frame', 'fake_math')))
(new / 'include/ps2_recompiled_stubs.h').write_text('')
(new / 'generated/fake_game.cpp').write_text((HERE / 'module/fake_game.cpp').read_text())
(new / 'table/register_functions_full.cpp').write_text(
    'g_ps2RecompiledFunctionTableBase = 0x100u;\n' + ''.join(
        f'    g_ps2RecompiledFunctionTable[{i}] = {n};\n' for i, n in enumerate(('fake_throw', 'fake_big_frame', 'fake_math'))))
mokbuild.write_table(new, src, 'elf', 'test')
mokbuild.write_forwards(new, src)
mokbuild.split_vu_blocks(new / 'vu1', src)
(src / 'game_000.cpp').write_text('#include "../new/generated/fake_game.cpp"\n')
(src / 'mok_module.cpp').write_bytes((work / 'kit/module/mok_module.cpp').read_bytes())
objects = []
for cpp in sorted(src.glob('*.cpp')):
    objects.append(f'src/{cpp.stem}.obj')
    subprocess.run([a.llvm / 'bin/clang.exe', '-c', *mokbuild.TARGET_FLAGS, '-I', 'kit/include', '-I', 'kit/module', '-I', 'new/include',
                    f'src/{cpp.name}', '-o', objects[-1]], cwd=work, check=True)
subprocess.run([a.llvm / 'bin/lld-link.exe', '/dll', '/noentry', '/nodefaultlib', '/machine:x64', '/out:mok_game.dll', '/opt:ref', '/opt:icf',
                '/highentropyva', '/nxcompat', *objects], cwd=work, check=True)
rt = a.repo.resolve() / 'ps2xRuntime'
(work / 'build.cmd').write_text(
    f'@call "{a.vcvars}" >nul\n@cl /nologo /std:c++20 /O2 /EHsc /MT /utf-8 /DWIN32_LEAN_AND_MEAN /DNOMINMAX /I"{rt / "include"}" /I"{rt.parent / "ps2xIOP/include"}" '
    f'/FI"{HERE.parent / "gamekit/host/mok_game_module_abi.h"}" /I"{HERE.parent / "gamekit/host"}" '
    f'"{HERE / "module/host_test.cpp"}" /Fe:host_test.exe /link /STACK:67108864\n', encoding='utf-8')
subprocess.run(['cmd', '/c', str(work / 'build.cmd')], cwd=work, check=True)
code = subprocess.run([str(work / 'host_test.exe'), 'mok_game.dll'], cwd=work).returncode
print('passed' if code == 0 else f'FAILED, exit code {code & 0xFFFFFFFF:#x}')
sys.exit(code != 0)
