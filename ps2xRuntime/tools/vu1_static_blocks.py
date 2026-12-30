#!/usr/bin/env python3
"""Find the game's VU1 blocks in its executable, without a play recording, and write them as C++.

usage: python vu1_static_blocks.py <SCUS_971.40> <output folder> [recorded trace ...]

Reads the VU1 microprograms out of the ELF's .vutext section (DMA tag + VIF MPG packets), walks every path
from every label with the same pipeline model as VU1Interpreter (ps2_vu1_core.cpp), and gives the blocks to
vu1_blockgen.py. tools/byog/byog.py --vu1-blocks does this. Recorded traces (MOK_VU_BLOCKGEN), when given,
are only used to check the result; the exit code is 1 if a recorded block is missing or different.

The files written contain the game's microcode: never commit or share them.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import vu1_blockgen as gen  # noqa: E402

M64 = 0xFFFFFFFFFFFFFFFF
MAX_STATES = 200000


class StaticBlocksError(Exception):
    pass


# ---- microprograms ----------------------------------------------------------------------------
def load_programs(elf):
    """[(name, 16 KB image, loaded ranges, entry addresses)]"""
    shoff = struct.unpack_from('<I', elf, 32)[0]
    n, stri = struct.unpack_from('<HH', elf, 48)
    sec = [struct.unpack_from('<10I', elf, shoff + 40 * i) for i in range(n)]
    name = lambda x: elf[sec[stri][4] + x[0]:elf.index(b'\0', sec[stri][4] + x[0])].decode()
    vt = next((s for s in sec if name(s) == '.vutext'), None)
    if vt is None:
        raise StaticBlocksError('the executable has no .vutext section')
    base, off, size = vt[3], vt[4], vt[5]
    symtab = next(s for s in sec if s[1] == 2)
    strs = sec[symtab[6]]
    labels, names = set(), {}
    for i in range(0, symtab[5], 16):
        so, value = struct.unpack_from('<II', elf, symtab[4] + i)
        if base <= value < base + size:
            s = elf[strs[4] + so:elf.index(b'\0', strs[4] + so)].decode('latin1')
            if s.startswith('_$'):
                labels.add(value)
            elif s and not s.startswith('.'):
                names[value] = s
    out, p = [], 0
    while p < size:
        tag = struct.unpack_from('<Q', elf, off + p)[0]
        if tag == 0:
            p += 16
            continue
        end = p + 16 + (tag & 0xFFFF) * 16
        img, ranges, where, v = bytearray(0x4000), [], {}, p + 8
        while v < end:
            code = struct.unpack_from('<I', elf, off + v)[0]
            v += 4
            cmd = (code >> 24) & 0x7F
            if cmd == 0x4A:  # MPG
                count, at = ((code >> 16 & 0xFF) or 256) * 8, (code & 0xFFFF) * 8
                img[at:at + count] = elf[off + v:off + v + count]
                ranges.append((at, at + count))
                for a in range(0, count, 8):
                    where[base + v + a] = at + a
                v += count
            elif cmd in (0x50, 0x51):
                break  # DIRECT data after the program
        if ranges:
            entries = {where[a] for a in labels if a in where} | {ranges[0][0]}
            out.append((names.get(base + p, hex(base + p)), bytes(img), ranges, sorted(entries)))
        p = end
    return out


# ---- decoding (decodeUpperUsage / decodeLowerUsage / finishDecodedPair) -------------------------
def lane(c):
    return 1 << (3 - c)


def upper_usage(u):
    op, dest, fs, ft, fd = u & 0x3F, (u >> 21) & 15, (u >> 11) & 31, (u >> 16) & 31, (u >> 6) & 31
    rd, wr, ar, aw = [], (0, 0), 0, 0
    if op <= 0x2F:
        rd.append((fs, dest))
        wr = (fd, dest)
        if op <= 0x1B:
            rd.append((ft, lane(op & 3)))
        elif op >= 0x28:
            rd.append((ft, 0xE if op == 0x2E else dest))
        if 8 <= op <= 0xF or op in (0x21, 0x23, 0x25, 0x27, 0x29, 0x2D, 0x2E):
            ar = dest
    elif op >= 0x3C:
        sp = (u & 3) | ((u >> 4) & 0x7C)
        if sp <= 0xF or 0x18 <= sp <= 0x1C or sp == 0x1E or 0x20 <= sp <= 0x2A or 0x2C <= sp <= 0x2E:
            rd.append((fs, dest))
            if sp <= 0x1B:
                rd.append((ft, lane(sp & 3)))
            elif sp >= 0x28:
                rd.append((ft, 0xE if sp == 0x2E else dest))
            aw = dest
            if 8 <= sp <= 0xF or sp in (0x21, 0x23, 0x25, 0x27, 0x29, 0x2D):
                ar = dest
        elif 0x10 <= sp <= 0x17 or sp == 0x1D:
            rd.append((fs, dest))
            wr = (ft, dest)
        elif sp == 0x1F:
            rd += [(fs, 0xE), (ft, 1)]
        elif sp not in (0x2F, 0x30):
            return None
    else:
        return None
    if wr[0] == 0 or wr[1] == 0:
        wr = (0, 0)
    return rd, wr, ar, aw


EFU = {0x70: 11, 0x71: 18, 0x72: 18, 0x73: 24, 0x74: 54, 0x75: 54, 0x76: 12, 0x77: 18, 0x78: 12, 0x79: 29,
       0x7A: 12, 0x7C: 54, 0x7D: 44}


class Low:
    __slots__ = ('pipe', 'lat', 'vilat', 'rd', 'wr', 'vr', 'vw', 'delays', 'waitp', 'store', 'flag', 'fdiv', 'efu')

    def __init__(self):
        self.pipe, self.lat, self.vilat, self.rd, self.wr, self.vr, self.vw = '', 0, 0, [], (0, 0), set(), 0
        self.delays = self.waitp = self.store = self.flag = False
        self.fdiv = self.efu = 0


def lower_usage(l):
    x = Low()
    if l in (0, 0x8000033C):
        return x
    op, dest = l >> 25, (l >> 21) & 15
    vt, vs = (l >> 16) & 31, (l >> 11) & 31
    it, is_, id_ = vt & 15, vs & 15, (l >> 6) & 15
    def ialu(vr, vw, delays=False):
        x.pipe, x.lat, x.vr, x.vw, x.delays = 'ialu', 1, set(vr), vw, delays
        return x
    if op == 0x00:
        x.pipe, x.lat, x.vr, x.wr = 'lsu', 4, {is_}, (vt, dest)
    elif op == 0x01:
        x.pipe, x.lat, x.vr, x.store = 'lsu', 1, {it}, True
        x.rd = [(vs, dest)]
    elif op == 0x04:
        x.pipe, x.lat, x.vr, x.vw = 'lsu', 4, {is_}, it
    elif op == 0x05:
        x.pipe, x.lat, x.vr, x.store = 'lsu', 1, {is_, it}, True
    elif op in (8, 9):
        ialu((is_,), it, True)
    elif op in (0x10, 0x12, 0x13):
        ialu((), 1)
    elif op in (0x11, 0x15):
        x.pipe, x.lat, x.flag = 'fmac', 4, True
    elif op in (0x14, 0x16, 0x17, 0x1C):
        ialu((), it)
    elif op in (0x18, 0x1A, 0x1B):
        ialu((is_,), it)
    elif op == 0x20:
        x.pipe = 'branch'
    elif op == 0x21:
        x.pipe, x.lat, x.vw = 'branch', 1, it
    elif op == 0x24:
        x.pipe, x.vr = 'branch', {is_}
    elif op == 0x25:
        x.pipe, x.lat, x.vr, x.vw = 'branch', 1, {is_}, it
    elif op in (0x28, 0x29):
        x.pipe, x.vr = 'branch', {is_, it}
    elif op in (0x2C, 0x2D, 0x2E, 0x2F):
        x.pipe, x.vr = 'branch', {is_}
    elif op == 0x40:
        f = l & 0x3F
        if f in (0x30, 0x31, 0x34, 0x35):
            ialu((is_, it), id_, True)
        elif f == 0x32:
            ialu((is_,), it, True)
        elif f < 0x3C:
            return None
        else:
            sp = (l & 3) | ((l >> 4) & 0x7C)
            fsf, ftf = lane((l >> 21) & 3), lane((l >> 23) & 3)
            if sp in (0x30, 0x31):
                x.pipe, x.lat, x.rd, x.wr = 'fmac', 4, [(vs, 15 if sp == 0x31 else dest)], (vt, dest)
            elif sp in (0x34, 0x36):
                x.pipe, x.lat, x.vilat, x.delays, x.vr, x.vw, x.wr = 'lsu', 4, 1, True, {is_}, is_, (vt, dest)
            elif sp in (0x35, 0x37):
                x.pipe, x.lat, x.delays, x.vr, x.vw, x.rd, x.store = 'lsu', 1, True, {it}, it, [(vs, dest)], True
            elif sp in (0x38, 0x3A):
                x.pipe, x.lat, x.rd = 'fdiv', 7 if sp == 0x38 else 13, [(vs, fsf), (vt, ftf)]
                x.fdiv = x.lat
            elif sp == 0x39:
                x.pipe, x.lat, x.rd, x.fdiv = 'fdiv', 7, [(vt, ftf)], 7
            elif sp == 0x3B:
                x.pipe = 'fdiv'
            elif sp == 0x3C:
                x.pipe, x.lat, x.delays, x.rd, x.vw = 'ialu', 1, True, [(vs, fsf)], it
            elif sp == 0x3D:
                x.pipe, x.lat, x.vr, x.wr = 'fmac', 4, {is_}, (vt, dest)
            elif sp == 0x3E:
                x.pipe, x.lat, x.vr, x.vw = 'lsu', 4, {is_}, it
            elif sp == 0x3F:
                x.pipe, x.lat, x.vr, x.store = 'lsu', 1, {is_, it}, True
            elif sp in (0x40, 0x41, 0x64):
                x.pipe, x.lat, x.wr = 'fmac', 4, (vt, dest)
            elif sp in (0x42, 0x43):
                x.pipe, x.lat, x.rd = 'ialu', 1, [(vs, fsf)]
            elif sp in (0x68, 0x69):
                x.pipe, x.lat, x.vw = 'ialu', 1, it
            elif sp == 0x6C:
                x.pipe, x.lat, x.vr = 'xgkick', 2, {is_}
            elif sp in EFU:
                x.pipe, x.lat, x.efu = 'efu', EFU[sp], EFU[sp]
                x.rd = [(vs, 0xE if sp <= 0x73 else 0xC if sp == 0x74 else 0xA if sp == 0x75 else
                         0xF if sp == 0x76 else fsf)]
            elif sp == 0x7B:
                x.pipe, x.waitp = 'efu', True
            else:
                return None
    else:
        return None
    x.vr.discard(0)
    if x.wr[0] == 0 or x.wr[1] == 0:
        x.wr = (0, 0)
    return x


class Pair:
    pass


def decode(img, pc):
    p = Pair()
    p.lower, p.upper = struct.unpack_from('<II', img, pc)
    p.ibit, p.ebit = bool(p.upper >> 31), bool(p.upper >> 30 & 1)
    p.halt = bool(p.upper & 0x18000000)
    up, low = upper_usage(p.upper), Low() if p.ibit else lower_usage(p.lower)
    if up is None or low is None:
        return None
    rd, p.uwr, acc_read, p.accw = up
    # addVfRead merges lanes of one register; at most two registers per unit.
    p.deps = sorted({r * 4 + c for r, lanes in rd + low.rd for c in range(4) if lanes & lane(c)})
    p.acc = [c for c in range(4) if acc_read & lane(c)]
    p.low = low
    p.lwr = low.wr if low.wr[0] and low.wr[0] != p.uwr[0] else (0, 0)
    p.vilat = low.vilat or low.lat
    p.flags = (1 if gen.upper_producer(p.upper) else 0) + (1 if low.flag else 0)
    if gen.upper_decode(p.upper) is None:
        raise StaticBlocksError(f'upper op without decoder at {pc:#x}')
    p.info = bytes([(1 if p.ibit else 0) | (2 if low.delays else 0), *p.uwr, *p.lwr, p.accw,
                    low.vw, p.vilat if low.vw else 0])
    p.branch = low.lat is not None and low.pipe == 'branch'
    p.kick = low.pipe == 'xgkick'
    return p


# ---- pipeline state, all times relative to the current cycle --------------------------------------
class State:
    __slots__ = ('vf', 'vi', 'acc', 'fdiv', 'efu', 'efures', 'flags', 'viw', 'store', 'backup', 'xg')

    def __init__(self):
        self.vf, self.vi, self.acc = {}, {}, {}
        self.fdiv, self.efu, self.efures = 0, (0, 0), 0
        self.flags, self.viw = (), ()  # ready times / (ready, reg) in queue order
        self.store, self.backup, self.xg = 0, 0, False

    def copy(self):
        s = State()
        s.vf, s.vi, s.acc = dict(self.vf), dict(self.vi), dict(self.acc)
        for f in ('fdiv', 'efu', 'efures', 'flags', 'viw', 'store', 'backup', 'xg'):
            setattr(s, f, getattr(self, f))
        return s

    def key(self):
        return (tuple(sorted(self.vf.items())), tuple(sorted(self.vi.items())), tuple(sorted(self.acc.items())),
                self.fdiv, self.efu, self.efures, tuple(sorted(self.flags)),
                tuple(sorted(self.viw, key=lambda e: e[0])), self.store, self.backup, self.xg)

    def advance(self):
        """One cycle; returns the commit mask (blockDueMask)."""
        mask = 0
        if 1 in self.flags:
            mask |= 1
        if self.fdiv == 1:
            mask |= 2
        if 1 in self.efu:
            mask |= 4
        if self.store == 1:
            mask |= 8
        if any(r == 1 for r, _ in self.viw):
            mask |= 0x20
        self.vf = {k: r - 1 for k, r in self.vf.items() if r > 1}
        self.vi = {k: r - 1 for k, r in self.vi.items() if r > 1}
        self.acc = {k: r - 1 for k, r in self.acc.items() if r > 1}
        self.fdiv = max(self.fdiv - 1, 0)
        self.efu = tuple(max(r - 1, 0) for r in self.efu)
        self.efures = max(self.efures - 1, 0)
        self.flags = tuple(r - 1 for r in self.flags if r > 1)
        self.viw = tuple((r - 1, g) for r, g in self.viw if r > 1)
        self.store = max(self.store - 1, 0)
        return mask

    def ready(self, p):
        r = 0
        for d in p.deps:
            r = max(r, self.vf.get(d, 0))
        for d in p.low.vr:
            r = max(r, self.vi.get(d, 0))
        for d in p.acc:
            r = max(r, self.acc.get(d, 0))
        if p.low.pipe == 'fdiv':
            r = max(r, self.fdiv)
        if p.low.pipe == 'efu':
            r = max(r, self.efures)
        if p.low.waitp:
            r = max(r, *self.efu)
        return r

    def issue(self, p):
        """Everything the pair queues (before its own cycle advances)."""
        low = p.low
        self.flags += (4,) * p.flags
        if low.fdiv:
            self.fdiv = low.fdiv
        if low.efu:
            e = list(self.efu)
            e[e.index(0)] = low.efu
            self.efu, self.efures = tuple(e), low.efu - 1
        if low.store:
            self.store = 1
        if p.kick:
            self.xg = True
        self.backup = 0
        for reg, lanes in (p.uwr, p.lwr):
            for c in range(4):
                if reg and lanes & lane(c):
                    self.vf[reg * 4 + c] = 4
        for c in range(4):
            if p.accw & lane(c):
                self.acc[c] = 1
        if low.vw:
            self.vi[low.vw] = p.vilat
            self.viw += ((p.vilat, low.vw),)
            if low.delays:
                self.backup = low.vw

    def signature(self, phase):
        """blockSignature() when m_cycle & 7 == phase. It walks the buckets by absolute index, so the
        same pipeline state has up to 8 signatures."""
        h = 1469598103934665603

        def mix(x):
            nonlocal h
            h = ((h ^ x) * 1099511628211) & M64
        for k in sorted(self.vf):
            mix(k << 8 | self.vf[k])
        for k in sorted(self.vi):
            mix(0x10000 | k << 8 | self.vi[k])
        for k in sorted(self.acc):
            mix(0x20000 | k << 8 | self.acc[k])
        if self.fdiv:
            mix(0x30000 | self.fdiv)
        for i in range(2):
            if self.efu[i]:
                mix(0x40000 | i << 8 | self.efu[i])
        mix(0x50000 | self.efures)
        for b in range(8):
            rel = (b - phase) & 7
            for r in self.flags:
                if r & 7 == rel:
                    mix(0x60000 | r)
            for r, g in self.viw:
                if r & 7 == rel:
                    mix(0xB0000 | g << 8 | r)
        if self.store:
            mix(0x70000 | self.store)
        if self.backup:
            mix(0x80000 | self.backup)
        if self.xg:
            mix(0x90000)
        return h


# ---- exploration ----------------------------------------------------------------------------------
def explore(name, img, ranges, entries):
    """{(pc, state key): block}. A block has the recorder's fields plus its successors (pc, state)."""
    def loaded(pc):
        return any(a <= pc < b for a, b in ranges)
    cache = {}

    def pair_at(pc):
        if pc not in cache:
            cache[pc] = decode(img, pc) if loaded(pc) else None
        return cache[pc]

    links = set()  # possible JR targets: every BAL/JALR return address of the program
    for a, b in ranges:
        for pc in range(a, b, 8):
            p = pair_at(pc)
            if p and p.low.pipe == 'branch' and p.lower >> 25 in (0x21, 0x25):
                links.add((pc + 16) & 0x3FFF)
                prev = pair_at(pc - 8) if pc >= 8 else None
                if prev and prev.branch and prev.lower >> 25 not in (0x24, 0x25):  # evil branch link
                    links.add((pc - 8 + 8 + gen.imm11(prev.lower) * 8 + 8) & 0x3FFF)
    fresh = State()
    todo = [(pc, fresh, None) for pc in entries]
    blocks = {}
    while todo:
        pc0, st0, pend = todo.pop()
        key = (pc0, st0.key(), pend)
        if key in blocks:
            continue
        if len(blocks) >= MAX_STATES:
            raise StaticBlocksError(f'{name}: more than {MAX_STATES} pipeline states')
        blk = blocks[key] = {'pc': pc0, 'state': st0, 'pend': pend, 'stalls': [], 'info': b'', 'masks': [],
                             'reason': 0, 'succ': [], 'waited': [], 'kick_wait': False}
        st, pc, pairs, cycles = st0.copy(), pc0, 0, 0
        has_kick = False
        ebit = False
        targets = [pend] if pend is not None else None  # resolved at the end of the delay slot
        delay = 0 if pend is not None else None
        prev_branch = False
        if pend is not None:
            blk['reason'] |= 0x10  # entered with a branch pending: the dispatcher never compiles it
        while True:
            p = pair_at(pc)
            if p is None:
                blk['reason'] |= 0x40  # left the program or reserved instruction
                break
            pending = targets is not None
            if p.kick and not pairs and st0.xg:
                # The interpreter waits for the transfer in flight before it looks for a block, so this
                # state never enters compiled code (it would overwrite the packet being copied).
                blk['reason'] |= 8
                if not pending:
                    blk['waited'] = [(pc, s, None) for s in kick_waits(st)]
                    break
            if p.kick and pairs and not pending and (has_kick or st0.xg):
                # the interpreter closes the block here and waits for the transfer in between
                # Only a transfer that is over already lets the block chain on; after a wait the
                # dispatcher has to look at the state.
                first, *waited = kick_waits(st)
                blk['succ'].append((pc, first, None))
                blk['waited'] = [(pc, s, None) for s in waited]
                break
            if p.kick and pairs and st.xg:
                blk['reason'] |= 8
                break
            stall = st.ready(p)
            if p.kick and stall:
                blk['reason'] |= 8
            if p.halt:
                blk['reason'] |= 2
            if stall > 254:
                blk['reason'] |= 1
            blk['stalls'].append(min(stall, 255))
            for _ in range(stall):
                blk['masks'].append(st.advance())
            pairs += 1
            has_kick = has_kick or p.kick
            st.issue(p)
            new = None
            if p.branch:
                op = p.lower >> 25
                if op in (0x24, 0x25):
                    new = sorted(links)
                else:
                    new = [(pc + 8 + gen.imm11(p.lower) * 8) & 0x3FFF]
                    if op not in (0x20, 0x21):
                        new.append(None)  # not taken
            blk['info'] += p.info
            blk['masks'].append(st.advance())
            next_pc = (pc + 8) & 0x3FFF
            if ebit:
                # program over: the next MSCNT continues here with everything flushed
                s = State()
                s.backup = st.backup
                blk['succ'].append((next_pc, s, None))
                break
            if p.ebit:
                ebit = True
                blk['ebit'] = True
            if delay == 0:
                # this pair was the delay slot
                if new is not None:
                    blk['reason'] |= 0x80
                    for first in targets:
                        for second in new:
                            at = next_pc if first is None else first
                            for s in ends(st, blk, has_kick):
                                blk['succ'].append((at, s, second))
                    break
                for t in targets:
                    for s in ends(st, blk, has_kick):
                        blk['succ'].append((next_pc if t is None else t, s, None))
                break
            if new is not None:
                targets, delay = new, 0
            pc = next_pc
        blk['pairs'], blk['cycles'] = pairs, len(blk['masks'])
        blk['words'] = bytes(img[pc0:pc0 + 8 * pairs])
        todo += blk['succ'] + blk['waited']
        # A compiled block picks its successor by pc and transfer state alone.
        chain = {}
        for spc, s, pend2 in blk['succ']:
            if chain.setdefault((spc, s.xg, pend2), s.key()) != s.key():
                raise StaticBlocksError(f'{name}: block {pc0:#x} has two states for its successor {spc:#x}')
    return blocks


def ends(st, blk, has_kick):
    """Exit states: a transfer that may be in flight has either finished or not."""
    if not st.xg:
        return [st]
    done = st.copy()
    done.xg = False
    return [st, done]


def kick_waits(st):
    """States in which a kick that waited for the previous transfer can start."""
    out, seen = [], set()
    s = st.copy()
    s.xg = False
    while True:
        k = s.key()
        if k in seen:
            return out
        seen.add(k)
        out.append(s.copy())
        s.advance()


# ---- flags nothing reads ------------------------------------------------------------------------
NEVER = 1 << 30
FLAG_READERS = (0x14, 0x16, 0x17, 0x18, 0x1A, 0x1B)  # FSEQ FSAND FSOR FMEQ FMAND FMOR


def sticky_unread(programs):
    """True when no program reads the sticky status bits and none sets flags itself (FSSET, FCSET)."""
    for _, img, ranges, _ in programs:
        for a, b in ranges:
            for pc in range(a, b, 8):
                lower, upper = struct.unpack_from('<II', img, pc)
                op = lower >> 25
                if upper >> 31:
                    continue
                imm = (lower >> 10 & 0x800) | (lower & 0x7FF)
                if op in (0x11, 0x15) or op in (0x14, 0x17) or (op == 0x16 and imm & 0xFC0):
                    return False
    return True


def mark_unread_flags(blocks):
    """b['dead']: the pairs whose MAC and status flags are replaced, on every path, before a pair reads them.
    What is left when a program ends counts as read. Only valid when sticky_unread() holds."""
    for b in blocks.values():
        t, b['lands'], b['reads'], b['clips'] = 0, [], [], set()
        for k in range(b['pairs']):
            t += b['stalls'][k]
            lower, upper = struct.unpack_from('<II', b['words'], 8 * k)
            if gen.upper_producer(upper) == 'fmac':
                b['lands'].append((t + 4, k))
            elif gen.upper_producer(upper) == 'clip':
                b['clips'].add(t + 4)
            if not upper >> 31 and lower >> 25 in FLAG_READERS:
                b['reads'].append(t)
            t += 1

    index = {k: i for i, k in enumerate(blocks)}
    order = list(blocks.values())
    ends_here = [bool(b.get('ebit') or b['waited'] or not b['succ'] or b['reason'] & 0x43) for b in order]
    after = [[index.get((spc, s.key(), pend), -1) for spc, s, pend in b['succ']] for b in order]
    known = {}

    def read_later(start):
        """Can flags landing at cycle `at` of block i (0: before it) be read, with a replacement landing at `by`?"""
        todo, seen, answer = [start], {start}, False
        while todo:
            state = todo.pop()
            if state in known:
                if known[state]:
                    answer = True
                    break
                continue
            i, at, by = state
            b = order[i]
            by = min([by] + [j for j, _ in b['lands'] if j > at])
            if any(at <= t < by for t in b['reads']):
                answer = True
                break
            if by <= b['cycles']:
                continue
            if ends_here[i] or -1 in after[i]:
                answer = True
                break
            for n in after[i]:
                state = (n, max(at - b['cycles'], 0), by - b['cycles'] if by <= b['cycles'] + 4 else NEVER)
                if state not in seen:
                    seen.add(state)
                    todo.append(state)
        if answer:
            known[start] = True
        else:
            known.update((state, False) for state in seen)
        return answer

    for i, b in enumerate(order):
        b['dead'] = {k for j, k in b['lands'] if not read_later((i, j, NEVER))}

    # Flags the block before left in flight: 'idle' has the cycles (1-3) where they are neither read nor a CLIP.
    clips = [set() for _ in order]  # cycles at which a CLIP of an earlier block may land
    todo = list(range(len(order)))
    while todo:
        i = todo.pop()
        b = order[i]
        out = {j - b['cycles'] for j in clips[i] | b['clips'] if j > b['cycles']}
        targets = [(n, out) for n in after[i] if n >= 0]
        if out:
            targets += [(index[key], {1, 2, 3}) for key in ((spc, s.key(), pend) for spc, s, pend in b['waited']) if key in index]
        for n, add in targets:
            if not add <= clips[n]:
                clips[n] |= add
                todo.append(n)
    for i, b in enumerate(order):
        b['idle'] = {j for j in (1, 2, 3) if j <= b['cycles'] and j not in clips[i] and not read_later((i, j, NEVER))}


# ---- output -----------------------------------------------------------------------------------------
def block_key(pc, sig, wh):
    return ((((pc << 48) ^ sig) * 0x9E3779B97F4A7C15) & M64) ^ wh


def flatten(all_blocks):
    """Trace records {(pc, sig, words hash): record}, one per signature of each state."""
    out = {}
    for blocks in all_blocks:
        hashes = {k: gen.fnv(b['words']) for k, b in blocks.items()}
        for k, b in blocks.items():
            if b['reason'] or not b['pairs'] or b['pend'] is not None:
                continue
            for ph in range(8):
                sig = b['state'].signature(ph)
                rec = out.setdefault((b['pc'], sig, hashes[k]), {'b': b, 'succ': {}, 'clash': False, 'dead': set(b.get('dead', ())), 'idle': set(b.get('idle', ()))})
                rec['dead'] &= b.get('dead', set())
                rec['idle'] &= b.get('idle', set())
                if rec['b'] is not b and any(rec['b'][f] != b[f] for f in ('stalls', 'masks', 'info')):
                    rec['clash'] = True
                if b.get('ebit'):
                    continue
                for spc, ss, pend in b['succ']:
                    t = blocks.get((spc, ss.key(), pend))
                    if t is None or t['reason'] or not t['pairs'] or pend is not None:
                        continue
                    ssig = ss.signature((ph + b['cycles']) & 7)
                    rec['succ'][block_key(spc, ssig, hashes[(spc, ss.key(), pend)])] = 1 if ss.xg else 0
    return out


def write_trace(path, recs, nosticky=False):
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        for (pc, sig, wh), r in sorted(recs.items()):
            b = r['b']
            f.write(f"block pc={pc:04x} sig={sig:016x} pairs={b['pairs']} cycles={b['cycles']} runs=2 "
                    f"varies={int(r['clash'])} unclean=0 stalls={','.join(map(str, b['stalls']))} words={b['words'].hex()} "
                    f"info={b['info'].hex()} masks={bytes(b['masks']).hex()} xg={int(b['state'].xg)} dead={','.join(map(str, sorted(r['dead'])))} idle={','.join(map(str, sorted(r['idle'])))} nosticky={int(nosticky)} reason=0 wh={wh:016x} "
                    f"key={block_key(pc, sig, wh):016x} succ={';'.join(f'{k:016x}:{v}' for k, v in sorted(r['succ'].items()))}\n")


def check(recs, paths, programs):
    seen = {}
    for path in paths:
        for b in gen.parse(path):
            seen.setdefault((b['pc'], b['sig'], b['wh']), []).append(b)
    code = [p[1] for p in programs]
    game = {k: v for k, v in seen.items() if any(c[k[0]:k[0] + len(v[0]['words'])] == v[0]['words'] for c in code)}
    print(f'recorded keys {len(seen)}; in the ELF microprograms {len(game)}')
    ok = miss = wrong = skipped = ok_runs = miss_runs = 0
    for k, lst in sorted(game.items(), key=lambda e: e[0][:2]):
        b = lst[0]
        runs = sum(x['runs'] * x['cycles'] for x in lst)
        if any(x['varies'] or x['unclean'] or x['reason'] & 0xFF for x in lst):
            skipped += 1
            continue
        r = recs.get(k)
        if r is None:
            miss += 1
            miss_runs += runs
            print(f"  missing pc={k[0]:04x} sig={k[1]:016x} pairs={b['pairs']} runs={sum(x['runs'] for x in lst)}")
            continue
        s = r['b']
        same = (s['pairs'] == b['pairs'] and s['cycles'] == b['cycles'] and s['stalls'] == b['stalls'] and
                s['info'] == b['info'] and bytes(s['masks']) == b['masks'] and s['state'].xg == b['xg'])
        if same:
            ok += 1
            ok_runs += runs
        else:
            wrong += 1
            diff = [f for f, x, y in (('pairs', s['pairs'], b['pairs']), ('stalls', s['stalls'], b['stalls']),
                                      ('info', s['info'], b['info']), ('masks', bytes(s['masks']), b['masks'])) if x != y]
            print(f"  differs pc={k[0]:04x} sig={k[1]:016x} {diff}")
    print(f'compilable recorded keys: found and identical {ok}, found but different {wrong}, missing {miss}; '
          f'not compilable in the recording {skipped}')
    print(f'share of recorded VU1 cycles covered {100.0 * ok_runs / max(1, ok_runs + miss_runs):.3f}%')
    return ok > 0 and not miss and not wrong


def generate(elf, out_dir, traces=()):
    """Writes ps2_vu1_blocks_generated.inc and ps2_vu1_blocks_table.cpp to out_dir.

    Returns (programs, blocks written, whether every recorded block was found, None without traces)."""
    programs = load_programs(elf)
    found = [explore(*program) for program in programs]
    nosticky = sticky_unread(programs)
    if nosticky:
        for blocks in found:
            mark_unread_flags(blocks)
    recs = flatten(found)
    os.makedirs(out_dir, exist_ok=True)
    trace = os.path.join(out_dir, 'static_blocks.trace')
    try:
        write_trace(trace, recs, nosticky)
        blocks = gen.merge([trace])
    finally:
        if os.path.exists(trace):
            os.remove(trace)
    with open(os.path.join(out_dir, 'ps2_vu1_blocks_generated.inc'), 'w', encoding='utf-8', newline='\n') as inc, \
            open(os.path.join(out_dir, 'ps2_vu1_blocks_table.cpp'), 'w', encoding='utf-8', newline='\n') as table:
        chosen, stats = gen.emit(blocks, inc, table, 1)
    print(f"flags left out of {stats['unread_flags']} operations")
    return len(programs), len(chosen), check(recs, traces, programs) if traces else None


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    with open(sys.argv[1], 'rb') as f:
        programs, blocks, same = generate(f.read(), sys.argv[2], sys.argv[3:])
    print(f'{programs} VU1 programs, {blocks} blocks written to {sys.argv[2]}')
    return 1 if same is False else 0


if __name__ == '__main__':
    sys.exit(main())
