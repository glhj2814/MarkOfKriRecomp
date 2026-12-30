#!/usr/bin/env python3
"""Puts function names into a crash report from a player, with our private .pdb. Windows only; needs nothing but Python.

  python tools/crash/symbolize.py <report.txt or its folder> [--pdb <file or folder> ...] [--out <file>]

--pdb: the .pdb files, or folders that are searched with their subfolders. Default: the environment variable
MOK_SYMBOLS (folders separated by ;). A .pdb is only used when it has the build id written in the report, so an archive
with every release can be given as a whole. docs/crash_reports.md says where the .pdb of a release is kept.
A line "ps2EntryRunner.exe+0x1234" becomes "ps2EntryRunner.exe+0x1234  function+0x12 [file:line]".
"""
import argparse
import ctypes
import os
import re
import sys
from ctypes import wintypes
from pathlib import Path

MODULE = re.compile(r'^[* ] (?P<name>.+?)  base 0x(?P<base>[0-9A-F]+)  size 0x(?P<size>[0-9A-F]+)  id (?P<id>[0-9A-F]{32})-(?P<age>\d+)\s*$')
FRAME = re.compile(r'^(?P<lead>\s*(?:#(?P<n>\d+)\s+|Where: ))(?P<name>.+?)\+0x(?P<off>[0-9A-F]+)(?P<rest>.*)$')


class SymbolInfo(ctypes.Structure):
    _fields_ = [('SizeOfStruct', wintypes.ULONG), ('TypeIndex', wintypes.ULONG), ('Reserved', ctypes.c_uint64 * 2),
                ('Index', wintypes.ULONG), ('Size', wintypes.ULONG), ('ModBase', ctypes.c_uint64), ('Flags', wintypes.ULONG),
                ('Value', ctypes.c_uint64), ('Address', ctypes.c_uint64), ('Register', wintypes.ULONG), ('Scope', wintypes.ULONG),
                ('Tag', wintypes.ULONG), ('NameLen', wintypes.ULONG), ('MaxNameLen', wintypes.ULONG), ('Name', ctypes.c_wchar * 1024)]


class Line(ctypes.Structure):
    _fields_ = [('SizeOfStruct', wintypes.DWORD), ('Key', ctypes.c_void_p), ('LineNumber', wintypes.DWORD),
                ('FileName', ctypes.c_wchar_p), ('Address', ctypes.c_uint64)]


def pdb_id(path):
    """The build id of a .pdb, as reports have it: the GUID in stream 1 and the age in stream 3, which every new link
    over an existing .pdb counts up. None when it is not a .pdb."""
    try:
        with open(path, 'rb') as f:
            head = f.read(56)
            if not head.startswith(b'Microsoft C/C++ MSF 7.00\r\n\x1aDS'):
                return None
            block, _, _, size, _, map_at = (int.from_bytes(head[32 + 4 * i:36 + 4 * i], 'little') for i in range(6))

            def words(data):
                return [int.from_bytes(data[i:i + 4], 'little') for i in range(0, len(data) - 3, 4)]

            def read(blocks, length):
                out = b''
                for b in blocks:
                    if len(out) >= length:
                        break
                    f.seek(b * block)
                    out += f.read(block)
                return out[:length]
            count = (size + block - 1) // block
            f.seek(map_at * block)
            directory = words(read(words(f.read(count * 4)), size))
            sizes = [0 if s == 0xFFFFFFFF else s for s in directory[1:1 + directory[0]]]
            at, streams = 1 + directory[0], []
            for s in sizes[:4]:
                n = (s + block - 1) // block
                streams.append(directory[at:at + n])
                at += n
            info, age = read(streams[1], 28), read(streams[3], 12)
    except (OSError, IndexError):
        return None
    g = info[12:28]
    return f'{int.from_bytes(g[:4], "little"):08X}{int.from_bytes(g[4:6], "little"):04X}{int.from_bytes(g[6:8], "little"):04X}{g[8:].hex().upper()}-{int.from_bytes(age[8:12], "little")}'


def find_pdbs(places, wanted):
    found = {}
    for place in places:
        p = Path(place)
        for f in [p] if p.is_file() else sorted(p.rglob('*.pdb')) if p.is_dir() else []:
            i = pdb_id(f)
            if i in wanted and i not in found:
                found[i] = f
    return found


class Symbols:
    def __init__(self):
        self.dll = ctypes.WinDLL('dbghelp')
        self.process = ctypes.c_void_p(0x4D4F4B)  # any number that is not a real process
        d = self.dll
        d.SymInitializeW.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p, wintypes.BOOL]
        d.SymLoadModuleExW.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_wchar_p, ctypes.c_uint64, wintypes.DWORD,
                                       ctypes.c_void_p, wintypes.DWORD]
        d.SymLoadModuleExW.restype = ctypes.c_uint64
        d.SymFromAddrW.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64), ctypes.POINTER(SymbolInfo)]
        d.SymGetLineFromAddrW64.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.POINTER(wintypes.DWORD), ctypes.POINTER(Line)]
        d.SymSetOptions(0x2 | 0x10 | 0x200)  # undecorated names, lines, fail quietly
        if not d.SymInitializeW(self.process, None, False):
            sys.exit('dbghelp.dll does not start')

    def load(self, pdb, base, size):
        return self.dll.SymLoadModuleExW(self.process, None, str(pdb), None, base, size, None, 0) != 0

    def name(self, address, exact):
        """exact: the address itself is meant, not the return address after a call."""
        look = address if exact else address - 1
        info = SymbolInfo(MaxNameLen=1000, SizeOfStruct=SymbolInfo.Name.offset + 4)  # as C has it, padding included
        info.SizeOfStruct = 88
        off = ctypes.c_uint64()
        if not self.dll.SymFromAddrW(self.process, look, ctypes.byref(off), ctypes.byref(info)):
            return None
        text = f'{info.Name}+0x{address - info.Address:X}'
        line, column = Line(), wintypes.DWORD()
        line.SizeOfStruct = ctypes.sizeof(Line)
        if self.dll.SymGetLineFromAddrW64(self.process, look, ctypes.byref(column), ctypes.byref(line)):
            text += f' [{os.path.basename(line.FileName)}:{line.LineNumber}]'
        return text


def symbolize(text, places):
    """The report with names, and notes about what could not be done."""
    lines, notes, modules = text.splitlines(), [], {}
    for l in lines:
        if m := MODULE.match(l):
            modules.setdefault(m['name'].lower(), (int(m['base'], 16), int(m['size'], 16), m['id'] + '-' + m['age'], l[0] == '*'))
    if not modules:
        return text, ['the list "Loaded files" is missing: the report is not complete']
    pdbs = find_pdbs(places, {m[2] for m in modules.values()})
    symbols, loaded = Symbols(), set()
    for name, (base, size, build, used) in modules.items():
        if build in pdbs and symbols.load(pdbs[build], base, size):
            loaded.add(name)
            notes.append(f'{name}: {pdbs[build]}')
        elif used and name in ('ps2entryrunner.exe', 'markofkrilauncher.exe'):
            notes.append(f'{name}: NO .pdb with build id {build} was found')
    out, exact_next = [], False
    for l in lines:
        m = FRAME.match(l)
        if m and m['name'].lower() in loaded:
            base = modules[m['name'].lower()][0]
            # Frame 0 is where the thread was. In the list of a thrown exception every frame is a return address.
            exact = m['n'] is None or (int(m['n']) == 0 and not exact_next)
            if n := symbols.name(base + int(m['off'], 16), exact):
                l = f'{m["lead"]}{m["name"]}+0x{m["off"]}{m["rest"]}  {n}'
        if l.startswith('== '):
            exact_next = 'exception thrown' in l
        out.append(l)
    return '\n'.join(out) + '\n', notes


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('report', type=Path)
    ap.add_argument('--pdb', action='append', default=[], help='a .pdb or a folder with them')
    ap.add_argument('--out', type=Path, help='write there instead of to the screen')
    a = ap.parse_args()
    report = a.report / 'report.txt' if a.report.is_dir() else a.report
    places = a.pdb or [p for p in os.environ.get('MOK_SYMBOLS', '').split(';') if p]
    if not places:
        sys.exit('No .pdb given: use --pdb or set MOK_SYMBOLS')
    text, notes = symbolize(report.read_text(encoding='utf-8-sig', errors='replace'), places)
    for n in notes:
        print('#', n, file=sys.stderr)
    if a.out:
        a.out.write_text(text, encoding='utf-8')
    else:
        sys.stdout.reconfigure(encoding='utf-8')
        sys.stdout.write(text)


if __name__ == '__main__':
    main()
