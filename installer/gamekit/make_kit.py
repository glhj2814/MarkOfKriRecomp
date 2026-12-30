#!/usr/bin/env python3
"""Assembles the game kit: what the installer needs on the player's PC to compile the game code.

usage: python make_kit.py <repository or exported copy> <new kit folder>

Only the port's own sources go in: our headers, the stand-in C++ headers, the VU1 helpers cut out of
ps2_vu1_core.cpp, and the byog.py scripts. Everything taken from the runtime is copied or cut at packaging time, so
the kit cannot drift from it; a piece that is no longer found stops the run.
"""
import re
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
FORWARDED = {'progressXgkick', 'execLower', 'reportReservedInstruction'}  # answered by the exe (MokVuHost)
# Every function of ps2_vu1_core.cpp that vu1_blockgen.py writes calls to.
VU_ROOTS = ['laneForComponent', 'vuBlkBits', 'vuBlkClipFlags', 'vuBlkDiv', 'vuBlkFlags', 'vuBlkFloatAsInt', 'vuBlkFloatToInt',
            'vuBlkFtoi4', 'vuBlkHi', 'vuBlkIntBits', 'vuBlkLaneMask', 'vuBlkLo', 'vuBlkMask', 'vuBlkN', 'vuBlkN4', 'vuBlkN4r',
            'vuBlkN4v', 'vuBlkSelect', 'vuBlkStoreDest', 'vuBlkVf0', 'vuFastFmacFlagsV', 'vuFmacFlagsZeroV']
VU_MEMBERS = ['applyDest', 'applyDestAcc', 'applyFmacDest', 'applyFmacDestAcc', 'calculateFmacProductSticky', 'commitFlagBucket',
              'commitViBucket', 'queueClip', 'queueFlagEntry', 'queueQ', 'queueViWrite', 'recordViWriteForBranch']


class KitError(Exception):
    pass


def read(path):
    return path.read_text(encoding='utf-8-sig').replace('\r\n', '\n')


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)


def between(text, start, end, what):
    """From the line that starts with `start` up to (not including) the next one that starts with `end`."""
    a = text.find('\n' + start)
    b = text.find('\n' + end, a + 1) if a >= 0 else -1
    if a < 0 or b < 0 or text.count('\n' + start) != 1:
        raise KitError(f'{what}: "{start.strip()}" ... "{end.strip()}" not found; make_kit.py needs an update')
    return text[a + 1:b + 1]


def braces(text, at):
    """End of the {...} that opens at or after `at`. Enough for our own sources: no braces in strings there."""
    depth, i = 0, text.index('{', at)
    while True:
        depth += {'{': 1, '}': -1}.get(text[i], 0)
        i += 1
        if depth == 0:
            return i


def cut_vu_helpers(core, generator):
    """The functions of ps2_vu1_core.cpp the blocks need, and whatever those call, in file order."""
    found = {}
    for m in re.finditer(r'^    (?:VU_FORCEINLINE|constexpr|static inline)\s[^;{}()]*?\b(\w+)\(', core, re.M):
        found.setdefault(m.group(1), (m.start(), 'free'))
    for m in re.finditer(r'^(?:VU_FORCEINLINE )?[^\s#/{}][^;{}()\n]*?\bVU1Interpreter::(\w+)\(', core, re.M):
        found.setdefault(m.group(1), (m.start(), 'member'))
    missing = [n for n in VU_ROOTS + VU_MEMBERS if n not in found]
    if missing:
        raise KitError('ps2_vu1_core.cpp no longer has: ' + ', '.join(missing))
    # And the ones that came later: every vu... helper the generator names.
    later = sorted({n for n in re.findall(r'\b(vu\w+)\(', generator) if found.get(n, (0, ''))[1] == 'free'} - set(VU_ROOTS))
    wanted, todo = {}, VU_ROOTS + VU_MEMBERS + later
    while todo:
        name = todo.pop()
        if name in wanted or name in FORWARDED:
            continue
        start, kind = found[name]
        body = core[start:braces(core, start)]
        wanted[name] = (start, kind, body)
        todo += [n for n in set(re.findall(r'\b(\w+)\(', body)) if n in found and n != name]
    out = []
    for start, kind, body in sorted(wanted.values()):
        if kind == 'member' and not body.startswith('VU_FORCEINLINE'):
            body = 'inline ' + body
        out.append(re.sub(r'^    ', '', body, flags=re.M) if kind == 'free' else body)
    return '// Cut from ps2xRuntime/src/lib/vu/ps2_vu1_core.cpp by make_kit.py. Do not edit.\n#pragma once\n\n' + '\n\n'.join(out) + '\n', sorted(wanted)


def make(repo, kit):
    rt = repo / 'ps2xRuntime'
    if kit.exists() and any(kit.iterdir()):
        raise KitError(f'{kit} is not empty')
    shutil.copytree(HERE / 'include', kit / 'include', dirs_exist_ok=True)
    shutil.copytree(HERE / 'module', kit / 'module')
    shutil.copyfile(HERE / 'host' / 'mok_game_module_abi.h', kit / 'include' / 'mok_game_module_abi.h')
    inc = kit / 'include'

    # Whole files of ours.
    for src, dst in (('include/ps2_runtime_macros.h', 'ps2_runtime_macros.h'), ('include/ps2_call_list.h', 'ps2_call_list.h'),
                     ('include/runtime/ps2_address.h', 'runtime/ps2_address.h'), ('include/runtime/ps2_vu1.h', 'runtime/ps2_vu1.h'),
                     ('src/lib/vu/ps2_vu1_detail.h', 'ps2_vu1_detail.h'), ('src/lib/vu/ps2_vu1_blocks.h', 'ps2_vu1_blocks.h')):
        write(inc / dst, read(rt / src))

    # The address constants of ps2_memory.h, without its classes.
    memory = read(rt / 'include/runtime/ps2_memory.h')
    constants = re.findall(r'^(?:inline )?constexpr (?:uint32_t|size_t) PS2_\w+ = [^;]+;', memory, re.M)
    if len(constants) < 20:
        raise KitError('ps2_memory.h: the address constants were not found')
    write(inc / 'runtime/ps2_memory.h', '// Constants of ps2xRuntime/include/runtime/ps2_memory.h, copied by make_kit.py.\n'
                                        '#pragma once\n#include <cstdint>\n' + '\n'.join(constants) + '\n')

    runtime = read(rt / 'include/ps2_runtime.h')
    context = between(runtime, 'struct alignas(16) R5900Context', '    R5900Context()', 'R5900Context')
    write(inc / 'mok_ctx_extracted.h',
          '// From ps2xRuntime/include/ps2_runtime.h, by make_kit.py. The game code never makes a context itself.\n#pragma once\n'
          + between(runtime, 'enum PS2Exception', '// PS2 CPU context', 'PS2Exception') + context + '};\n\n'
          + between(runtime, 'inline uint32_t getRegU32', 'inline constexpr uint32_t PS2_PATH_WATCH_ADDR', 'register helpers'))
    write(inc / 'mok_branch_kind_extracted.h', between(runtime, '    enum class GuestBranchKind', '    enum class MissingFunctionPolicy', 'GuestBranchKind'))

    helpers, names = cut_vu_helpers(read(rt / 'src/lib/vu/ps2_vu1_core.cpp'), read(rt / 'tools/vu1_blockgen.py'))
    write(inc / 'mok_vu_extracted.h', helpers)

    # The scripts that turn the player's executable into C++.
    write(kit / 'tools/byog/byog.py', read(repo / 'tools/byog/byog.py'))
    for n in ('vu1_static_blocks.py', 'vu1_blockgen.py'):
        write(kit / 'ps2xRuntime/tools' / n, read(rt / 'tools' / n))
    return names


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    try:
        cut = make(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve())
    except (KitError, OSError) as e:
        sys.exit(f'make_kit: {e}')
    print(f'kit written; VU1 functions cut: {len(cut)}')
