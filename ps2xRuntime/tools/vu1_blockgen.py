"""Generate the VU1 compiled blocks from a MOK_VU_BLOCKGEN trace.

usage: python vu1_blockgen.py <trace.txt>[,<trace2.txt>...] <vu source dir> [min_runs]

Writes ps2_vu1_blocks_generated.inc (block bodies, included in VU1Interpreter::run) and
ps2_vu1_blocks_table.cpp (the table the dispatcher searches).

Each block is straight-line C++: the recorded static schedule (stall cycles, and per cycle the
pipeline commits that were due), and per pair code specialised for its opcodes with constant
registers. Every emitted operation mirrors the interpreter (ps2_vu1_upper.cpp, ps2_vu1_lower.cpp
and the pair write-back in VU1Interpreter::run) so results stay bit-identical; opcodes without a
specialisation call execUpper/execLower. See docs/vu1-block-recompiler.md.
"""
import re
import os
import struct
import sys

PC_MASK = 0x3FFF  # VU1 micro memory


def fnv(data):
    h = 1469598103934665603
    for b in data:
        h = ((h ^ b) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return h


def parse(path):
    blocks = []
    for line in open(path, encoding='utf-8'):
        if not line.startswith('block '):
            continue
        fields = dict(kv.split('=', 1) for kv in line.split()[1:])
        stalls = fields.get('stalls', '')
        blocks.append({
            'pc': int(fields['pc'], 16),
            'sig': int(fields['sig'], 16),
            'pairs': int(fields['pairs']),
            'cycles': int(fields['cycles']),
            'runs': int(fields['runs']),
            'varies': fields['varies'] == '1',
            'unclean': fields['unclean'] == '1',
            'stalls': [int(x) for x in stalls.split(',')] if stalls else [],
            'words': bytes.fromhex(fields.get('words', '')),
            'info': bytes.fromhex(fields.get('info', '')),
            'masks': bytes.fromhex(fields.get('masks', '')),
            'xg': fields.get('xg', '0') == '1',
            'reason': int(fields.get('reason', '0'), 16),
            'succ': [tuple(e.split(':')) for e in fields.get('succ', '').split(';') if e],
            # Pairs whose MAC/status flags no program can read, and whether sticky flags are never read (vu1_static_blocks.py).
            'dead': {int(x) for x in fields.get('dead', '').split(',') if x},
            # Cycles where only unread flags of the block before can land.
            'idle': {int(x) for x in fields.get('idle', '').split(',') if x},
            'nosticky': fields.get('nosticky', '0') == '1',
        })
        b = blocks[-1]
        words = b['words']
        b['wh'] = int(fields['wh'], 16) if 'wh' in fields else (fnv(words) if words else None)
        # Successors: new traces name the successor's key, old ones only (pc, signature).
        succ = []
        for e in b['succ']:
            if len(e) == 2:
                succ.append(('key', int(e[0], 16), e[1] == '1'))
            else:
                succ.append(('pcsig', (int(e[0], 16), int(e[1], 16)), e[2] == '1'))
        b['succ'] = succ
    return blocks


def block_key(b):
    """The recorder's key: (pc, signature) mixed with the words hash."""
    return ((((b['pc'] << 48) ^ b['sig']) * 0x9E3779B97F4A7C15) & 0xFFFFFFFFFFFFFFFF) ^ (b['wh'] or 0)


def is_xgkick(lower):
    return (lower >> 25) == 0x40 and (lower & 0x3C) == 0x3C and ((lower & 3) | ((lower >> 4) & 0x7C)) == 0x6C


def ebit_pairs(b):
    return [k for k in range(b['pairs']) if struct.unpack_from('<I', b['words'], 8 * k + 4)[0] & 0x40000000]


def comps(dest):
    return [c for c in range(4) if dest & (8 >> c)]


def nv(expr):
    return f'vuNormalizeOperand({expr})'


def normalize_bits(bits):
    exp = bits & 0x7F800000
    if exp == 0:
        return bits & 0x80000000
    if exp == 0x7F800000:
        return (bits & 0x80000000) | 0x7F7FFFFF
    return bits


# ---------------------------------------------------------------------------------------------
# Upper unit (ps2_vu1_upper.cpp)
# ---------------------------------------------------------------------------------------------
def upper_is_nop(u):
    if (u & 0x3C) != 0x3C:
        return False
    sp = (u & 3) | ((u >> 4) & 0x7C)
    return sp in (0x2F, 0x30)


def upper_producer(u):
    """'fmac' / 'clip' when the upper op queues a flag-pipeline entry, else None."""
    d = upper_decode(u)
    if d is None or d['dest'] == 0 and d['kind'] != 'clip':
        return None
    return {'fmac': 'fmac', 'acc': 'fmac', 'clip': 'clip'}.get(d['kind'])


SHUF = {0: '_MM_SHUFFLE(0, 0, 0, 0)', 1: '_MM_SHUFFLE(1, 1, 1, 1)', 2: '_MM_SHUFFLE(2, 2, 2, 2)', 3: '_MM_SHUFFLE(3, 3, 3, 3)'}


def upper_decode(u):
    """Operation description for the vector emitter, or None (fall back to execUpper).
    kind: fmac (applyFmacDest -> VF), acc (applyFmacDestAcc), plain (applyDest -> VF), clip, nop."""
    if upper_is_nop(u):
        return {'kind': 'nop', 'dest': 0}
    op = u & 0x3F
    d = {'dest': (u >> 21) & 0xF, 'ft': (u >> 16) & 31, 'fs': (u >> 11) & 31, 'u': u}
    arith = {0: 'add', 1: 'sub', 2: 'madd', 3: 'msub', 4: 'max', 5: 'min', 6: 'mul'}
    if op < 0x3C:
        if op <= 0x1B:
            a = arith[op >> 2]
            d.update(op=a, x=('bc', op & 3), kind='plain' if a in ('max', 'min') else 'fmac')
            return d
        table = {0x1C: ('mul', 'q'), 0x1D: ('max', 'i'), 0x1E: ('mul', 'i'), 0x1F: ('min', 'i'),
                 0x20: ('add', 'q'), 0x21: ('madd', 'q'), 0x22: ('add', 'i'), 0x23: ('madd', 'i'),
                 0x24: ('sub', 'q'), 0x25: ('msub', 'q'), 0x26: ('sub', 'i'), 0x27: ('msub', 'i'),
                 0x28: ('add', 'v'), 0x29: ('madd', 'v'), 0x2A: ('mul', 'v'), 0x2B: ('max', 'v'),
                 0x2C: ('sub', 'v'), 0x2D: ('msub', 'v'), 0x2E: ('opmsub', 'v'), 0x2F: ('min', 'v')}
        if op not in table:
            return None
        a, x = table[op]
        d.update(op=a, x=(x, None), kind='plain' if a in ('max', 'min') else 'fmac')
        return d
    sp = (u & 3) | ((u >> 4) & 0x7C)
    if sp <= 0x0F or 0x18 <= sp <= 0x1B:
        d.update(op=arith[sp >> 2], x=('bc', sp & 3), kind='acc')
        return d
    if 0x10 <= sp <= 0x13:
        d.update(op='itof', scale={0x10: None, 0x11: '16.0f', 0x12: '4096.0f', 0x13: '32768.0f'}[sp], kind='plain')
        return d
    if 0x14 <= sp <= 0x17:
        d.update(op='ftoi', scale={0x14: '1.0f', 0x15: '16.0f', 0x16: '4096.0f', 0x17: '32768.0f'}[sp], kind='plain')
        return d
    if sp == 0x1D:
        d.update(op='abs', kind='plain')
        return d
    if sp == 0x1F:
        d.update(op='clip', kind='clip')
        return d
    table = {0x1C: ('mul', 'q'), 0x1E: ('mul', 'i'), 0x20: ('add', 'q'), 0x21: ('madd', 'q'), 0x22: ('add', 'i'),
             0x23: ('madd', 'i'), 0x24: ('sub', 'q'), 0x25: ('msub', 'q'), 0x26: ('sub', 'i'), 0x27: ('msub', 'i'),
             0x28: ('add', 'v'), 0x29: ('madd', 'v'), 0x2A: ('mul', 'v'), 0x2C: ('sub', 'v'), 0x2D: ('msub', 'v'),
             0x2E: ('opmula', 'v')}
    if sp not in table:
        return None
    a, x = table[sp]
    d.update(op=a, x=(x, None), kind='acc')
    return d


class Operands:
    """Block locals holding clamped (vuNormalizeOperand4) copies of VF registers and ACC. m_state always
    has the raw value too: the exact paths and the lower unit read that."""

    def __init__(self):
        self.names = {}
        self.count = 0

    def new(self):
        self.count += 1
        return f'n{self.count}'

    def read(self, reg, out):
        """Name of the clamped register, loading it (code appended to out) when no local holds it."""
        if reg == 0:
            return 'vuBlkVf0()'
        if reg not in self.names:
            name = self.names[reg] = self.new()
            where = 'm_state.acc' if reg == 'acc' else f'm_state.vf[{reg}]'
            out.append(f'        const __m128 {name} = vuBlkN4c(_mm_loadu_ps({where}));\n')
        return self.names[reg]

    def wrote(self, reg, value, lanes, out):
        """A write of `value` (already clamped) to some lanes of reg."""
        if lanes != 0xF:
            if reg not in self.names:
                return
            value = f'vuBlkSelect({value}, {self.names[reg]}, {lanes}u)'
        name = self.names[reg] = self.new()
        out.append(f'        const __m128 {name} = {value};\n')

    def forget(self, reg=None):
        if reg is None:
            self.names.clear()
        else:
            self.names.pop(reg, None)


def upper_code(u, static_id, ops, dead=None, nosticky=False):
    """C++ for the upper instruction (result left in `ur`), or None to fall back to execUpper.
    With static_id the flag result is kept in block locals (fm/fst/sk/fast<id> or cl<id>).
    dead: nothing reads this op's flags; 'landed' (they would land inside the block) leaves them out, 'queued'
    keeps an empty entry in the pipeline, because the next block is looked up by what is in flight."""
    d = upper_decode(u)
    if d is None:
        return None
    kind = d['kind']
    if kind == 'nop':
        return ''
    dest, fs, ft = d['dest'], d['fs'], d['ft']
    head = f'        m_currentUpperInstruction = 0x{u:08x}u;\n'
    if kind == 'clip':
        if static_id is None:
            return head + f'        queueClip(vuBlkClipFlags(m_state.vf[{fs}], m_state.vf[{ft}]));\n'
        # queueClip: the working clip shifts at issue; the entry's value lands later.
        return (head +
                f'        m_workingClip = ((m_workingClip << 6) | (vuBlkClipFlags(m_state.vf[{fs}], m_state.vf[{ft}]) & 0x3Fu)) & 0xFFFFFFu;\n'
                f'        cl{static_id} = m_workingClip;\n')
    if dest == 0:
        return ''  # no result and no flags (applyFmacDest/updateFmacFlags do nothing for dest 0)

    a = d['op']
    pre = []
    if a != 'itof':
        VS = ops.read(fs, pre)
        if a not in ('ftoi', 'abs') and d['x'][0] in ('bc', 'v'):
            VT = ops.read(ft, pre)
        if a in ('madd', 'msub', 'opmsub'):
            ACC = ops.read('acc', pre)
    o = pre + ['        {\n']
    if a == 'itof':
        o.append(f'            __m128 r = _mm_cvtepi32_ps(_mm_loadu_si128(reinterpret_cast<const __m128i *>(m_state.vf[{fs}])));\n')
        if d['scale']:
            o.append(f"            r = _mm_mul_ps(r, _mm_set1_ps(1.0f / {d['scale']}));\n")  # a power of two: exact
    elif a == 'ftoi':
        o.append(f"            const __m128 r = vuBlkFtoi4({VS}, {d['scale']});\n")
    elif a == 'abs':
        o.append(f'            const __m128 r = _mm_and_ps(vuBlkN4r({VS}), _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));\n')
    else:
        o.append(f'            const __m128 vs = {VS};\n')
        xk, xs = d['x']
        if a in ('max', 'min'):  # not arithmetic: the value itself is stored, so denormals must become zero here
            o.append('            const auto flush = [](__m128 v) { return vuBlkN4r(v); };\n')
        if xk == 'bc':
            o.append(f'            const __m128 x = _mm_shuffle_ps({VT}, {VT}, {SHUF[xs]});\n')
        elif xk == 'q':
            o.append('            const __m128 x = _mm_set1_ps(vuBlkN(m_state.q));\n')
        elif xk == 'i':
            o.append('            const __m128 x = _mm_set1_ps(vuBlkN(m_state.i));\n')
        elif a in ('opmsub', 'opmula'):
            o.append(f'            const __m128 vt = {VT};\n')
        else:
            o.append(f'            const __m128 x = {VT};\n')
        if a in ('madd', 'msub', 'opmsub'):
            o.append(f'            const __m128 acc = {ACC};\n')
        if a in ('opmsub', 'opmula'):
            # x: vs.y*vt.z, y: vs.z*vt.x, z: vs.x*vt.y, w: vs.w*vt.w (the w product only feeds sticky flags)
            o.append('            const __m128 sa = _mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1));\n'
                     '            const __m128 sb = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2));\n'
                     '            const __m128 p = _mm_mul_ps(sa, sb);\n')
            zero_w = '_mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0))'
            if a == 'opmsub':
                o.append(f'            const __m128 r = _mm_and_ps(_mm_sub_ps(acc, p), {zero_w});\n')
            else:
                o.append(f'            const __m128 r = _mm_and_ps(p, {zero_w});\n')
        else:
            if a in ('madd', 'msub'):
                o.append('            const __m128 p = _mm_mul_ps(vs, x);\n')
            expr = {'add': '_mm_add_ps(vs, x)', 'sub': '_mm_sub_ps(vs, x)', 'mul': '_mm_mul_ps(vs, x)',
                    'madd': '_mm_add_ps(acc, p)', 'msub': '_mm_sub_ps(acc, p)',
                    'max': '_mm_max_ps(flush(vs), flush(x))', 'min': '_mm_min_ps(flush(vs), flush(x))'}[a]
            o.append(f'            const __m128 r = {expr};\n')

    if kind == 'plain':
        o.append('            ur = r;\n        }\n')
        return ''.join(o)

    if dead:
        # The value alone. One operation is final: run() rounds toward zero (so no Inf) and flushes denormals, as the VU
        # does (also PCSX2's result, down to the sign of a zero).
        o.append('            ur = r;\n')
        if dead == 'queued':
            o.append('            queueUnreadFlags(V);\n')
        o.append('        }\n')
        return ''.join(o)

    # Exact result (and product) in double, for lanes whose float result is +-0: double holds every
    # product of two floats exactly, so 'exact == 0' is decided exactly (calculateFmacExactResult).
    def exact_lines(name, prod_only):
        if a in ('opmsub', 'opmula'):
            prod = lambda h: f'_mm_mul_pd({h}(sa), {h}(sb))'
            w_mask = not prod_only
        else:
            prod = lambda h: f'_mm_mul_pd({h}(vs), {h}(x))'
            w_mask = False
        lines = []
        for half, h in (('Lo', 'vuBlkLo'), ('Hi', 'vuBlkHi')):
            if prod_only or a in ('mul', 'opmula'):
                e = prod(h)
            elif a == 'add':
                e = f'_mm_add_pd({h}(vs), {h}(x))'
            elif a == 'sub':
                e = f'_mm_sub_pd({h}(vs), {h}(x))'
            elif a == 'madd':
                e = f'_mm_add_pd({h}(acc), {prod(h)})'
            elif a in ('msub', 'opmsub'):
                e = f'_mm_sub_pd({h}(acc), {prod(h)})'
            else:
                return None
            if half == 'Hi' and (w_mask or (a == 'opmula' and not prod_only)):
                e = f'_mm_and_pd({e}, _mm_castsi128_pd(_mm_set_epi64x(0, -1)))'
            lines.append(f'                const __m128d {name}{half} = {e};\n')
        return ''.join(lines)

    # Lanes whose float result is +-0 are exactly zero when: a sum or difference of two floats is zero (such a
    # sum is exact when it is that small); a product has a zero operand (else it underflowed). For ACC +- a
    # product: ACC and the product are both exactly zero, or the double recomputation says so.
    cross = a in ('opmsub', 'opmula')
    l, r_ = ('sa', 'sb') if cross else ('vs', 'x')
    zero = lambda v: f'_mm_cmpeq_ps({v}, _mm_setzero_ps())'
    retry = a in ('madd', 'msub', 'opmsub')
    if a in ('add', 'sub'):
        ez = '15u'
    else:
        o.append(f'            const __m128 pz = _mm_or_ps({zero(l)}, {zero(r_)});\n')
        ez = 'vuBlkMask(pz)' if not retry else f'vuBlkMask(_mm_and_ps(pz, {zero("acc")}))'
        if cross:
            ez = f'({ez} | 8u)'  # w is a constant zero

    # applyFmacDest / applyFmacDestAcc with the fast path inlined.
    sticky = '0u'
    if product_sum(u) and not nosticky:
        # calculateFmacProductSticky: normal products contribute only their sign, exact zeros theirs and Z;
        # anything else takes the interpreter's exact path.
        o.append(f'            uint32_t psMac = 0u, ps = 0u;\n'
                 f'            const bool psFast = vuBlkFlags(p, vuBlkMask(pz), {dest}u, psMac, ps);\n')
        sticky = f'psFast ? ps : (m_currentUpperInstruction = 0x{u:08x}u, calculateFmacProductSticky({dest}u))'
    tmp = 'm_tmpVf[0]' if kind == 'fmac' else 'm_tmpAcc'
    # The interpreter's exact path reads its operands through m_currentUpperInstruction.
    slow = (f'            {{\n                m_currentUpperInstruction = 0x{u:08x}u;\n'
            f'                alignas(16) float ra[4];\n                _mm_store_ps(ra, r);\n'
            f'                {"applyFmacDest(m_tmpVf[0], ra, " if kind == "fmac" else "applyFmacDestAcc(ra, "}{dest}u);\n'
            f'                ur = _mm_loadu_ps({tmp});\n            }}\n')
    if static_id is not None:
        k = static_id
        re = exact_lines('re', False) if retry else None
        zero_try = (f'            if (!fast{k})\n            {{\n{re}'
                    f'                fast{k} = vuFmacFlagsZeroV(r, reLo, reHi, {dest}u, fm{k}, fst{k});\n            }}\n') if re else ''
        o.append(f'            fast{k} = vuBlkFlags(r, {ez}, {dest}u, fm{k}, fst{k});\n' + zero_try +
                 f'            if (fast{k})\n            {{\n'
                 f'                sk{k} = {sticky};\n'
                 f'                ur = r;\n'
                 f'            }}\n            else\n' + slow)
    else:
        re = exact_lines('re', False) if retry else None
        zero_try = (f'            if (!fastR)\n            {{\n{re}'
                    f'                fastR = vuFmacFlagsZeroV(r, reLo, reHi, {dest}u, fm, fst);\n            }}\n') if re else ''
        o.append(f'            uint32_t fm = 0u, fst = 0u;\n'
                 f'            bool fastR = vuBlkFlags(r, {ez}, {dest}u, fm, fst);\n' + zero_try +
                 f'            if (fastR)\n            {{\n'
                 f'                FlagPipelineEntry fe{{}};\n'
                 f'                fe.valid = true;\n'
                 f'                fe.issueCycle = m_cycle;\n'
                 f'                fe.readyCycle = m_cycle + kFmacLatency;\n'
                 f'                fe.mac = fm;\n'
                 f'                fe.status = fst;\n'
                 f'                fe.extraSticky = {sticky};\n'
                 f'                fe.writesMac = true;\n'
                 f'                fe.writesStatus = true;\n'
                 f'                queueFlagEntry(fe);\n'
                 f'                ur = r;\n'
                 f'            }}\n            else\n' + slow)
    o.append('        }\n')
    return ''.join(o)


def product_sum(u):
    # calculateFmacProductSticky's productSum test.
    op = u & 0x3F
    sp = (u & 3) | ((u >> 4) & 0x7C) if op >= 0x3C else 0xFF
    return (0x08 <= op <= 0x0F or op in (0x21, 0x23, 0x25, 0x27, 0x29, 0x2D, 0x2E) or
            0x08 <= sp <= 0x0F or sp in (0x21, 0x23, 0x25, 0x27, 0x29, 0x2D))


# ---------------------------------------------------------------------------------------------
# Lower unit (ps2_vu1_lower.cpp). lower_code returns (code, writes_vi) or None for fallback; code
# assigns the new VI value to `nvi` when the op writes the pair's VI register.
# ---------------------------------------------------------------------------------------------
def imm11(w):
    v = w & 0x7FF
    return v - 0x800 if v & 0x400 else v


def rb(reg):
    # VU1Interpreter::readBranchVi
    if reg == 0:
        return '0'
    return f'(m_viBranchBackupValid && m_viBranchBackupReg == {reg} ? m_viBranchBackupValue : m_state.vi[{reg}])'


def branch_set(target):
    return (f'            m_state.branchPending = true;\n'
            f'            m_state.branchTarget = 0x{target:04x}u;\n'
            f'            m_state.branchDelay = 1;\n')


class Fallback(Exception):
    pass


def lower_code(l, pc, vi_reg):
    if l == 0 or l == 0x8000033C:
        return '', False
    op = l >> 25
    dest = (l >> 21) & 0xF
    it = (l >> 16) & 0xF
    is_ = (l >> 11) & 0xF
    vs = (l >> 11) & 31
    vd_i = (l >> 6) & 0xF

    def vi_out(target, expr):
        # The interpreter writes only when target != 0; the decoder then names that register.
        if target == 0:
            if vi_reg:
                raise Fallback()
            return '', False
        if vi_reg != target:
            raise Fallback()
        return f'        nvi = {expr};\n', True

    def addr(base_expr):
        return (f'            uint32_t addr = {base_expr} * 16u;\n'
                f'            addr &= (dataSize - 1u);\n'
                f'            if (addr + 16u <= dataSize)\n            {{\n')

    def qaddr(base_expr):
        return f'vuData + (({base_expr} * 16u) & (dataSize - 1u))'

    def load(base_expr):
        return f'        const __m128 LR = _mm_loadu_ps(reinterpret_cast<const float *>({qaddr(base_expr)}));\n'

    # A store lands one cycle later, before anything else can read VU memory: write it at issue.
    def store(base_expr):
        return (f'        vuBlkStoreDest(reinterpret_cast<float *>({qaddr(base_expr)}), '
                f'_mm_loadu_ps(m_state.vf[{vs}]), {dest}u);\n')

    def store_int(base_expr):
        val = f'static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[{it}] & 0xFFFF))'
        cs = comps(dest)
        if len(cs) == 1:
            return ('        {\n'
                    f'            const uint32_t val = {val};\n'
                    f'            std::memcpy({qaddr(base_expr)} + {4 * cs[0]}u, &val, 4);\n        }}\n')
        return (f'        vuBlkStoreDest(reinterpret_cast<float *>({qaddr(base_expr)}), '
                f'_mm_castsi128_ps(_mm_set1_epi32(static_cast<int>({val}))), {dest}u);\n')

    if op == 0x00:  # LQ
        return load(f'((uint32_t)(int32_t)(m_state.vi[{is_}] + ({imm11(l)})))'), False
    if op == 0x01:  # SQ
        return store(f'((uint32_t)(int32_t)(m_state.vi[{it}] + ({imm11(l)})))'), False
    if op == 0x04:  # ILW
        comp = next((c for c in range(4) if dest & (8 >> c)), 3)
        code, w = vi_out(it, f'm_state.vi[{it}]')
        if not w:
            return '', False
        return (code + '        {\n' + addr(f'((uint32_t)(int32_t)(m_state.vi[{is_}] + ({imm11(l)})))') +
                f'                uint32_t v;\n'
                f'                std::memcpy(&v, vuData + addr + {4 * comp}u, 4);\n'
                f'                nvi = (int32_t)(int16_t)(v & 0xFFFFu);\n'
                f'            }}\n        }}\n'), True
    if op == 0x05:  # ISW
        return store_int(f'((uint32_t)(int32_t)(m_state.vi[{is_}] + ({imm11(l)})))'), False
    if op in (0x08, 0x09):  # IADDIU / ISUBIU
        imm = (l & 0x7FF) | ((l >> 10) & 0x7800)
        return vi_out(it, f'(int16_t)(m_state.vi[{is_}] {"+" if op == 0x08 else "-"} {imm})')
    if op == 0x10:  # FCEQ
        return vi_out(1, f'((m_state.clip & 0xFFFFFFu) == 0x{l & 0xFFFFFF:06x}u) ? 1 : 0')
    if op == 0x12:  # FCAND
        return vi_out(1, f'((m_state.clip & 0x{l & 0xFFFFFF:06x}u) != 0) ? 1 : 0')
    if op == 0x13:  # FCOR
        return vi_out(1, f'((m_state.clip | 0x{l & 0xFFFFFF:06x}u) == 0xFFFFFFu) ? 1 : 0')
    if op in (0x14, 0x16, 0x17):  # FSEQ / FSAND / FSOR
        imm12 = (((l >> 21) & 1) << 11) | (l & 0x7FF)
        expr = {0x14: f'((m_state.status & 0xFFFu) == 0x{imm12:03x}u) ? 1 : 0',
                0x16: f'static_cast<int32_t>((m_state.status & 0xFFFu) & 0x{imm12:03x}u)',
                0x17: f'static_cast<int32_t>((m_state.status & 0xFFFu) | 0x{imm12:03x}u)'}[op]
        return vi_out(it, expr)
    if op == 0x1A:  # FMAND
        return vi_out(it, f'(int32_t)(m_state.mac & (uint32_t)(uint16_t)m_state.vi[{is_}])')
    if op == 0x1C:  # FCGET
        return vi_out(it, 'static_cast<int32_t>(m_state.clip & 0x0FFFu)')
    if op == 0x20:  # B
        target = (pc + 8 + imm11(l) * 8) & PC_MASK
        return '        {\n' + branch_set(target) + '        }\n', False
    if op == 0x21:  # BAL
        target = (pc + 8 + imm11(l) * 8) & PC_MASK
        code, w = vi_out(it, f'{(pc + 16) // 8}')
        return code + '        {\n' + branch_set(target) + '        }\n', w
    if op == 0x24:  # JR
        return ('        {\n'
                '            m_state.branchPending = true;\n'
                f'            m_state.branchTarget = ((uint32_t)(uint16_t){rb(is_)} * 8u) & 0x{PC_MASK:04x}u;\n'
                '            m_state.branchDelay = 1;\n'
                '        }\n'), False
    if op in (0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F):  # conditional branches
        target = (pc + 8 + imm11(l) * 8) & PC_MASK
        cond = {0x28: f'(int16_t){rb(is_)} == (int16_t){rb(it)}',
                0x29: f'(int16_t){rb(is_)} != (int16_t){rb(it)}',
                0x2C: f'(int16_t){rb(is_)} < 0',
                0x2D: f'(int16_t){rb(is_)} > 0',
                0x2E: f'(int16_t){rb(is_)} <= 0',
                0x2F: f'(int16_t){rb(is_)} >= 0'}[op]
        return f'        if ({cond})\n        {{\n' + branch_set(target) + '        }\n', False
    if op == 0x40:
        funct = l & 0x3F
        if funct == 0x30:  # IADD
            return vi_out(vd_i, f'(int16_t)(m_state.vi[{is_}] + m_state.vi[{it}])')
        if funct == 0x31:  # ISUB
            return vi_out(vd_i, f'(int16_t)(m_state.vi[{is_}] - m_state.vi[{it}])')
        if funct == 0x32:  # IADDI
            imm5 = (l >> 6) & 0x1F
            imm5 = imm5 - 32 if imm5 & 0x10 else imm5
            return vi_out(it, f'(int16_t)(m_state.vi[{is_}] + ({imm5}))')
        if funct == 0x34:  # IAND
            return vi_out(vd_i, f'm_state.vi[{is_}] & m_state.vi[{it}]')
        if funct == 0x35:  # IOR
            return vi_out(vd_i, f'm_state.vi[{is_}] | m_state.vi[{it}]')
        if funct >= 0x3C:
            f2 = (l & 3) | ((l >> 4) & 0x7C)
            if f2 == 0x30:  # MOVE
                return f'        const __m128 LR = _mm_loadu_ps(m_state.vf[{vs}]);\n', False
            if f2 == 0x31:  # MR32
                return (f'        const __m128 LR = _mm_shuffle_ps(_mm_loadu_ps(m_state.vf[{vs}]), _mm_loadu_ps(m_state.vf[{vs}]), '
                        '_MM_SHUFFLE(0, 3, 2, 1));\n'), False
            if f2 == 0x34:  # LQI
                vcode, w = vi_out(is_, f'(int16_t)(m_state.vi[{is_}] + 1)')
                return load(f'((uint32_t)(uint16_t)m_state.vi[{is_}])') + vcode, w
            if f2 == 0x35:  # SQI
                vcode, w = vi_out(it, f'(int16_t)(m_state.vi[{it}] + 1)')
                return store(f'((uint32_t)(uint16_t)m_state.vi[{it}])') + vcode, w
            if f2 == 0x36:  # LQD
                vcode, w = vi_out(is_, f'(int16_t)(m_state.vi[{is_}] - 1)')
                return load(f'((uint32_t)(uint16_t)(m_state.vi[{is_}] - {1 if is_ else 0}))') + vcode, w
            if f2 == 0x37:  # SQD
                vcode, w = vi_out(it, f'(int16_t)(m_state.vi[{it}] - 1)')
                return store(f'((uint32_t)(uint16_t)(m_state.vi[{it}] - {1 if it else 0}))') + vcode, w
            if f2 == 0x38:  # DIV
                fsf, ftf = (l >> 21) & 3, (l >> 23) & 3
                ft = (l >> 16) & 31
                return ('        {\n            uint32_t di = 0u;\n'
                        f'            const float quotient = vuBlkDiv(vuBlkN(m_state.vf[{vs}][{fsf}]), vuBlkN(m_state.vf[{ft}][{ftf}]), di);\n'
                        '            queueQ(quotient, 7u, di);\n        }\n'), False
            if f2 == 0x3D:  # MFIR
                return (f'        const __m128 LR = _mm_castsi128_ps(_mm_set1_epi32((int32_t)(int16_t)(m_state.vi[{is_}] & 0xFFFF)));\n'), False
            if f2 == 0x3E:  # ILWR
                comp = next((c for c in range(4) if dest & (8 >> c)), 3)
                code, w = vi_out(it, f'm_state.vi[{it}]')
                if not w:
                    return '', False
                return (code + '        {\n            uint32_t v;\n'
                        f"            std::memcpy(&v, {qaddr(f'((uint32_t)(uint16_t)m_state.vi[{is_}])')} + {4 * comp}u, 4);\n"
                        '            nvi = (int32_t)(int16_t)(v & 0xFFFFu);\n        }\n'), True
            if f2 == 0x3F:  # ISWR
                return store_int(f'((uint32_t)(uint16_t)m_state.vi[{is_}])'), False
            if f2 in (0x68, 0x69):  # XTOP / XITOP
                return vi_out(it, f"(int32_t)(m_state.{'top' if f2 == 0x68 else 'itop'} & 0x3FFu)")
            if f2 == 0x3B:  # WAITQ: the wait is part of the static schedule
                return '', False
            if f2 == 0x3C:  # MTIR
                comp = (l >> 21) & 3
                return vi_out(it, f'(int32_t)(int16_t)(vuBlkFloatAsInt(m_state.vf[{vs}][{comp}]) & 0xFFFF)')
    raise Fallback()


BRANCH_OPS = (0x20, 0x21, 0x24, 0x25, 0x28, 0x29, 0x2C, 0x2D, 0x2E, 0x2F)


# ---------------------------------------------------------------------------------------------
# Block bodies. The schedule is static: pair k issues at cycle offset t[k] from the block's entry
# cycle c0, and advance j (1-based) moves the clock to c0 + j, committing what the recorded mask
# says is due. Results that land inside the block are applied directly on their cycle (flags,
# VI); only results still in flight at the block's exit go through the interpreter's pipelines.
# ---------------------------------------------------------------------------------------------
def block_code(b, stats):
    n = b['pairs']
    masks = list(b['masks'])
    cycles = b['cycles']
    pairs = []
    t = 0
    for k in range(n):
        t += b['stalls'][k]
        lower, upper = struct.unpack_from('<II', b['words'], 8 * k)
        info = b['info'][8 * k:8 * k + 8]
        pairs.append({'k': k, 't': t, 'pc': b['pc'] + 8 * k, 'lower': lower, 'upper': upper,
                      'ibit': bool(info[0] & 1), 'delays': bool(info[0] & 2),
                      'uvf': (info[1], info[2]), 'lvf': (info[3], info[4]), 'acc': info[5],
                      'vi': (info[6], info[7])})
        t += 1
    assert t == cycles == len(masks), (hex(b['pc']), t, cycles, len(masks))

    # Flags: static unless the block holds ops that edit queued entries (FSSET/FCSET).
    lowers = [p['lower'] for p in pairs if not p['ibit']]
    static_flags = not any((l >> 25) in (0x11, 0x15) for l in lowers)
    producers = {}  # landing advance -> (kind, id)
    unread = set()  # landing advances of flags nothing reads
    for p in pairs:
        kind = upper_producer(p['upper']) if static_flags else None
        p['producer'] = None
        p['dead'] = None
        if kind == 'fmac' and p['k'] in b['dead']:
            p['dead'] = 'landed' if p['t'] + 4 <= cycles else 'queued'
            if p['dead'] == 'landed':
                unread.add(p['t'] + 4)
        elif kind and p['t'] + 4 <= cycles:
            p['producer'] = (kind, p['k'])
            producers[p['t'] + 4] = (kind, p['k'])

    # VI: static when every VI commit the recording saw is one of the block's own writes.
    vi_land = {}
    for p in pairs:
        reg, lat = p['vi']
        if reg and not p['ibit'] and p['t'] + lat <= cycles:
            later = [q for q in pairs if q['k'] > p['k'] and q['vi'][0] == reg and not q['ibit']
                     and q['t'] <= p['t'] + lat - 1]
            if not later:
                vi_land.setdefault(p['t'] + lat, []).append(p)
    vi_commit_cycles = {j for j in range(1, cycles + 1) if masks[j - 1] & 0x20}
    static_vi = vi_commit_cycles == set(vi_land.keys())
    if not static_vi:
        vi_land = {}

    # Leftover VF/ACC writeback events (budget stops) commit only while the lane's ready cycle
    # still matches, so blocks that meet them keep every ready cycle exact.
    full_ready = any(m & 0x50 for m in masks)
    # XGKICK: the transfer progresses every cycle once one is in flight.
    xg_start = 1 if b['xg'] else None
    for p in pairs:
        if not p['ibit'] and is_xgkick(p['lower']) and xg_start is None:
            xg_start = p['t'] + 1
    ebits = ebit_pairs(b)
    decl = ['        const uint64_t c0 = m_cycle;\n        __m128 ur = _mm_setzero_ps();\n        (void)ur;\n']
    for p in pairs:
        if p['producer']:
            k = p['k']
            if p['producer'][0] == 'fmac':
                decl.append(f'        uint32_t fm{k} = 0u, fst{k} = 0u, sk{k} = 0u;\n        bool fast{k} = false;\n')
            else:
                decl.append(f'        uint32_t cl{k} = 0u;\n')
    for lst in vi_land.values():
        for p in lst:
            decl.append(f"        int32_t nv{p['k']} = 0;\n")
    stats['static_flag_blocks'] += 1 if static_flags else 0
    stats['static_vi_blocks'] += 1 if static_vi else 0

    ops = Operands()
    stored = set()  # advances whose store was already written at issue

    def advance(j):
        mask = masks[j - 1]
        if j in stored:
            mask &= ~0x08
        if mask & 0x10:
            ops.forget()
        if mask & 0x40:
            ops.forget('acc')
        bj = f'static_cast<uint32_t>(c0 + {j}u) & kBucketMask'
        o = []
        prod = producers.get(j)
        if prod:
            kind, k = prod
            if kind == 'fmac':
                o.append(f'        if (fast{k})\n        {{\n'
                         f'            m_state.mac = fm{k};\n'
                         f'            const uint32_t cur = fst{k} & 0xFu;\n'
                         f'            m_state.status = (m_state.status & 0xFF0u) | cur | ((cur | sk{k}) << 6);\n'
                         f'        }}\n        else\n            commitFlagBucket({bj});\n')
            else:
                o.append(f'        m_state.clip = cl{k};\n')
        elif mask & 0x01 and j in b['idle']:
            o.append(f'        m_flagBucketCount[{bj}] = 0u;\n')
        elif mask & 0x01 and j not in unread:
            o.append(f'        commitFlagBucket({bj});\n')
        xg_now = xg_start is not None and j >= xg_start
        if mask & 0x0E or xg_now:
            o.append(f'        m_cycle = c0 + {j}u;\n')
        if mask & 0x02:
            o.append('        commitFdiv(V);\n')
        if mask & 0x04:
            o.append('        commitEfu(V);\n')
        if mask & 0x08:
            o.append('        commitStore(V);\n')
        if mask & 0x10:
            o.append(f'        commitVfBucket({bj});\n')
        if static_vi:
            if j <= 3 and j in vi_land:
                # A write the previous block left in flight (at most 3 cycles) can land on the same cycle.
                o.append(f'        if (m_viBucketCount[{bj}] != 0u)\n            commitViBucket({bj});\n')
            for p in vi_land.get(j, []):
                o.append(f"        m_state.vi[{p['vi'][0]}] = static_cast<int16_t>(nv{p['k']});\n")
        elif mask & 0x20:
            o.append(f'        commitViBucket({bj});\n')
        if mask & 0x40:
            o.append(f'        commitAccBucket({bj});\n')
        if xg_now:
            o.append('        if (m_xgkick.active)\n            progressXgkick();\n')
        return ''.join(o)

    # The old value of a VI register is kept for the next pair only: record it where that pair may read it.
    def may_read_backup(q):
        if q['ibit']:
            return False
        if (q['lower'] >> 25) in BRANCH_OPS:
            return True
        try:
            lower_code(q['lower'], q['pc'], q['vi'][0])
        except Fallback:
            return True
        return False

    # The usual shape: one branch, in the second to last pair, no E bit. Nothing is pending at a block's entry
    # (VU1Interpreter::run) and nothing in between looks, so where the program goes is settled at the end.
    branches = [p['k'] for p in pairs if not p['ibit'] and (p['lower'] >> 25) in BRANCH_OPS]
    plain_branch = branches == [n - 2] and not ebits
    no_branch = not branches and not ebits

    out = decl
    j = 0
    seen_branch = False
    backup_known_clear = False
    for p in pairs:
        k, pc, lower, upper = p['k'], p['pc'], p['lower'], p['upper']
        out.append(f'        // 0x{pc:04x}: {upper:08x} {lower:08x}  t={p["t"]}\n')
        while j < p['t']:
            j += 1
            out.append(advance(j))
        pair_at = len(out)

        ucode = upper_code(upper, k if p['producer'] else None, ops, p['dead'], b['nosticky'])
        upper_fallback = ucode is None
        if p['dead']:
            stats['unread_flags'] += 1
            if upper_fallback:
                raise RuntimeError(f'pair 0x{pc:04x}: unread flags without a decoder')
        if upper_fallback:
            stats['upper_fallback'] += 1
            ucode = f'        execUpper(0x{upper:08x}u);\n'
        out.append(ucode)

        vi_reg, vi_lat = p['vi']
        is_branch_op = False
        writes_vi = False
        if p['ibit']:
            out.append(f'        m_state.i = vuBlkBits(0x{normalize_bits(lower):08x}u);\n')
            lcode = ''
        else:
            is_branch_op = (lower >> 25) in BRANCH_OPS
            try:
                lcode, writes_vi = lower_code(lower, pc, vi_reg)
                if is_branch_op:
                    lcode = f'        m_state.pc = 0x{pc:04x}u;\n' + lcode
            except Fallback:
                stats['lower_fallback'] += 1
                pre = f'        const int32_t oldVi = m_state.vi[{vi_reg}];\n' if vi_reg else ''
                lcode = (pre + f'        m_state.pc = 0x{pc:04x}u;\n'
                         f'        m_state.cycles = m_cycle;\n'
                         f'        execLower(0x{lower:08x}u, vuData, dataSize, *C.gs, C.memory, 0x{upper:08x}u);\n')
                if vi_reg:
                    lcode += (f'        nvi = m_state.vi[{vi_reg}];\n'
                              f'        m_state.vi[{vi_reg}] = oldVi;\n')
                writes_vi = bool(vi_reg)
            if vi_reg and not writes_vi:
                raise RuntimeError(f'block 0x{b["pc"]:04x}: pair 0x{pc:04x} writes vi{vi_reg} but no value')
        if writes_vi:
            out.append('        {\n        int32_t nvi = 0;\n')
        lower_vector = 'const __m128 LR = ' in lcode
        if lower_vector:
            lcode = lcode.replace('const __m128 LR = ', f'const __m128 lr{k} = ')
        if 'vuBlkStoreDest(reinterpret_cast<float *>(vuData' in lcode or 'std::memcpy(vuData' in lcode:
            stored.add(p['t'] + 1)
        out.append(lcode)
        records = p['delays'] and writes_vi and (k == n - 1 or may_read_backup(pairs[k + 1]))
        if not backup_known_clear and not records:
            out.append('        m_viBranchBackupValid = false;\n')
            backup_known_clear = True

        # VF/ACC results are visible at issue (readers interlock on the ready cycles); the ready
        # cycle matters only for results still in flight when the block exits.
        after = []  # clamped copies of the results, declared outside the braces below
        for src, (reg, lanes) in (('m_tmpVf[0]', p['uvf']), ('m_tmpVf[1]', p['lvf'])):
            if reg and lanes:
                if src == 'm_tmpVf[0]' and not upper_fallback:
                    out.append(f'        vuBlkStoreDest(m_state.vf[{reg}], ur, {lanes}u);\n')
                    if upper_decode(upper)['op'] == 'ftoi':
                        ops.forget(reg)  # integers: not clamped
                    else:
                        ops.wrote(reg, 'ur', lanes, after)
                elif src == 'm_tmpVf[1]' and lower_vector:
                    out.append(f'        vuBlkStoreDest(m_state.vf[{reg}], lr{k}, {lanes}u);\n')
                    ops.forget(reg)
                else:
                    ops.forget(reg)
                for c in comps(lanes):
                    if upper_fallback if src == 'm_tmpVf[0]' else not lower_vector:
                        out.append(f'        m_state.vf[{reg}][{c}] = {src}[{c}];\n')
                    if full_ready or p['t'] + 4 > cycles:
                        out.append(f"        m_vfReady[{reg * 4 + c}u] = c0 + {p['t'] + 4}u;\n")
        if p['acc']:
            if not upper_fallback:
                out.append(f"        vuBlkStoreDest(m_state.acc, ur, {p['acc']}u);\n")
                ops.wrote('acc', 'ur', p['acc'], after)
            else:
                ops.forget('acc')
            for c in comps(p['acc']):
                if upper_fallback:
                    out.append(f'        m_state.acc[{c}] = m_tmpAcc[{c}];\n')
                if full_ready or p['t'] + 1 > cycles:
                    out.append(f"        m_accReady[{c}] = c0 + {p['t'] + 1}u;\n")
        if writes_vi:
            if static_vi and any(q is p for lst in vi_land.values() for q in lst):
                out.append(f'        nv{k} = nvi;\n')
                if p['t'] <= 2:
                    # Supersedes a write of the previous block that is still in flight (queueViWrite).
                    out.append(f"        m_viLatestWrite[{vi_reg}] = ++m_nextWriteSequence;\n"
                               f"        m_viReady[{vi_reg}] = c0 + {p['t'] + vi_lat}u;\n")
            elif static_vi and p['t'] + vi_lat <= cycles:
                pass  # superseded before it lands: the interpreter never commits it
            else:
                out.append(f'        queueViWrite({vi_reg}u, nvi, {vi_lat}u);\n')
            if records:
                out.append(f'        recordViWriteForBranch({vi_reg}u, m_state.vi[{vi_reg}]);\n')
                backup_known_clear = False
            out.append('        }\n')
        out.extend(after)

        seen_branch = seen_branch or is_branch_op
        if plain_branch or no_branch:
            if k == n - 1:
                out.append(f'        m_state.pc = 0x{(pc + 8) & PC_MASK:04x}u;\n')
                if plain_branch:
                    out.append('        if (m_state.branchPending)\n        {\n'
                               f'            m_state.pc = m_state.branchTarget & 0x{PC_MASK:04x}u;\n'
                               '            m_state.branchPending = false;\n'
                               '            m_state.branchDelay = 0;\n        }\n')
        elif seen_branch or k >= n - 2:
            out.append(f'        m_state.pc = 0x{(pc + 8) & PC_MASK:04x}u;\n'
                       '        if (m_state.branchPending)\n        {\n'
                       '            if (m_state.branchDelay == 0u)\n            {\n'
                       f'                m_state.pc = m_state.branchTarget & 0x{PC_MASK:04x}u;\n'
                       '                m_state.branchPending = false;\n            }\n'
                       '            else\n                --m_state.branchDelay;\n        }\n')
        if k in ebits:
            out.append('        m_state.ebit = true;\n')
        if USES_CLOCK.search(''.join(out[pair_at:])):
            out.insert(pair_at, f"        m_cycle = c0 + {p['t']}u;\n")
        j += 1
        out.append(advance(j))
    assert j == cycles
    out.append(f'        m_cycle = c0 + {cycles}u;\n        m_state.cycles = m_cycle;\n')
    return ''.join(out)


# Whatever reads m_cycle, directly or inside.
USES_CLOCK = re.compile(r'm_cycle|queue|commit|exec|applyFmac|Xgkick|calculate|startE|memory|reportReserved')


MEMBER_FUNCS = ('queueVfWrite', 'queueAccWrite', 'queueViWrite', 'recordViWriteForBranch', 'queueStore', 'queueQ', 'queueClip',
                'queueFlagEntry', 'applyFmacDest', 'applyFmacDestAcc', 'calculateFmacProductSticky', 'execUpper',
                'execLower', 'commitFlagBucket', 'commitVfBucket', 'commitViBucket', 'commitAccBucket', 'progressXgkick')


def qualify(code):
    """Block bodies are static functions of a local class in run(): reach members through V."""
    code = re.sub(r'(?<![\w.])(m_\w+)', r'V.\1', code)
    code = re.sub(r'(?<![\w.])(' + '|'.join(MEMBER_FUNCS) + r')\(', r'V.\1(', code)
    code = re.sub(r'(?<![\w.])(vuData|dataSize)\b', r'C.\1', code)
    return code


PROLOGUE = """// Generated by tools/vu1_blockgen.py from a MOK_VU_BLOCKGEN trace. Do not edit.
// Included inside VU1Interpreter::run(); see ps2_vu1_blocks.h. Each block is a static function of
// a local class (same private access as run()) so that the compiler optimises it on its own.
struct VuBlk
{
    struct Ctx
    {
        uint8_t *vuData;
        uint32_t dataSize;
        GS *gs;
        PS2Memory *memory;
        uint64_t budgetEnd;
        const uint8_t *valid;
    };
    // The pieces of commitDuePipelines() the schedule needs.
    static VU_FORCEINLINE void commitFdiv(VU1Interpreter &V)
    {
        if (V.m_fdiv.valid && V.m_fdiv.readyCycle <= V.m_cycle)
        {
            V.m_state.q = V.m_fdiv.value;
            const uint32_t currentDi = V.m_fdiv.statusDi & 0x30u;
            V.m_state.status = (V.m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
            V.m_fdiv = {};
        }
    }
    static VU_FORCEINLINE void commitEfu(VU1Interpreter &V)
    {
        for (ScalarPipelineEntry &entry : V.m_efu)
        {
            if (entry.valid && entry.readyCycle <= V.m_cycle)
            {
                V.m_state.p = entry.value;
                entry = {};
            }
        }
    }
    static VU_FORCEINLINE void commitStore(VU1Interpreter &V)
    {
        if (V.m_store.valid && V.m_store.readyCycle <= V.m_cycle)
        {
            if (V.m_activeVuData && V.m_store.address + 16u <= V.m_activeVuDataSize)
            {
                uint32_t oldWords[4]{};
                std::memcpy(oldWords, V.m_activeVuData + V.m_store.address, sizeof(oldWords));
                for (uint32_t component = 0; component < 4u; ++component)
                {
                    if ((V.m_store.laneMask & laneForComponent(component)) != 0u)
                        oldWords[component] = V.m_store.words[component];
                }
                std::memcpy(V.m_activeVuData + V.m_store.address, oldWords, sizeof(oldWords));
            }
            V.m_store = {};
        }
    }
    // Flags nothing reads, still in flight when the block ends: they only take their place in the pipeline.
    static VU_FORCEINLINE void queueUnreadFlags(VU1Interpreter &V)
    {
        const uint64_t ready = V.m_cycle + kFmacLatency;
        const uint32_t bidx = static_cast<uint32_t>(ready) & kBucketMask;
        uint8_t &count = V.m_flagBucketCount[bidx];
        if (count >= V.m_flagBuckets[bidx].size())
            return;
        FlagPipelineEntry &e = V.m_flagBuckets[bidx][count++];
        e.valid = true;
        e.issueCycle = V.m_cycle;
        e.readyCycle = ready;
        e.writesMac = e.writesStatus = e.writesSticky = e.writesClip = false;
    }
    static VU_FORCEINLINE bool canChain(VU1Interpreter &V, const Ctx &C, uint32_t id, uint32_t cycles)
    {
        return C.valid[id] != 0u && V.m_cycle + cycles + 8u <= C.budgetEnd && !V.m_stopRequested;
    }
"""


def emit(blocks, inc, table, min_runs):
    def compilable(b):
        if b['varies'] or b['unclean'] or b['runs'] < min_runs or (b['reason'] & 0xFF):
            return False
        if len(b['masks']) != b['cycles'] or len(b['info']) != 8 * b['pairs'] or len(b['words']) != 8 * b['pairs']:
            return False
        # A branch in a branch's delay slot ("evil branch") jumps through the first target, which
        # the interpreter models (VU1Interpreter::run) and the straight-line block code does not.
        if b['words']:
            branch_at = []
            for k in range(b['pairs']):
                lower, _ = struct.unpack_from('<II', b['words'], 8 * k)
                ibit = bool(b['info'][8 * k] & 1)
                branch_at.append(not ibit and (lower >> 25) in BRANCH_OPS)
            if any(branch_at[k] and branch_at[k + 1] for k in range(len(branch_at) - 1)):
                return False
        ebits = ebit_pairs(b)
        # E-bit: only as the block's second-to-last pair (the last is its delay slot).
        if ebits and (ebits != [b['pairs'] - 2]):
            return False
        return True
    chosen = [b for b in blocks if compilable(b)]
    chosen.sort(key=lambda b: (b['pc'], b['sig'], b['wh'] or 0))
    stats = {'upper_fallback': 0, 'lower_fallback': 0, 'chains': 0, 'static_flag_blocks': 0, 'static_vi_blocks': 0, 'unread_flags': 0}
    ids = {block_key(b): n for n, b in enumerate(chosen)}
    by_pcsig = {}
    for n, b in enumerate(chosen):
        by_pcsig.setdefault((b['pc'], b['sig']), []).append(n)
    w = inc.write
    w(PROLOGUE)
    for n, b in enumerate(chosen):
        w(f"\n    // pc=0x{b['pc']:04x} sig={b['sig']:016x} pairs={b['pairs']} cycles={b['cycles']} runs={b['runs']}\n")
        w(f'    static __declspec(noinline) int32_t b{n}(VU1Interpreter &V, const Ctx &C)\n    {{\n')
        body = block_code(b, stats)
        if ebit_pairs(b):
            w(qualify(body))
            w('        return -2; // program end\n    }\n')
            continue
        targets = set()
        for kind, ref, sxg in b['succ']:
            ms = [ids[ref]] if kind == 'key' and ref in ids else by_pcsig.get(ref, []) if kind == 'pcsig' else []
            for m in ms:
                targets.add((chosen[m]['pc'], m, sxg))
        for spc, m, sxg in sorted(targets):
            stats['chains'] += 1
            body += (f"        if (m_state.pc == 0x{spc:04x}u && m_xgkick.active == {'true' if sxg else 'false'} && "
                     f"canChain(V, C, {m}u, {chosen[m]['cycles']}u))\n            return {m};\n")
        w(qualify(body))
        w('        return -1;\n    }\n')
    w('};\n\n')
    w('const auto runCompiledBlock = [&](uint32_t id) -> int32_t\n{\n')
    if chosen:
        w('    const VuBlk::Ctx ctx{vuData, dataSize, &gs, memory, budgetEnd, blockValid};\n')
        w('    int32_t next = static_cast<int32_t>(id);\n')
        w('    while (next >= 0)\n    {\n        switch (next)\n        {\n')
        for n in range(len(chosen)):
            w(f'        case {n}: next = VuBlk::b{n}(*this, ctx); break;\n')
        w('        default: next = -1; break;\n        }\n    }\n    return next;\n')
    else:
        w('    (void)id;\n    return -1;\n')
    w('};\n')
    t = table.write
    t('// Generated by tools/vu1_blockgen.py from a MOK_VU_BLOCKGEN trace. Do not edit.\n')
    t('#include "ps2_vu1_blocks.h"\n\nnamespace ps2vu1blocks\n{\n')
    if chosen:
        t('    const CompiledBlock kGeneratedBlocks[] = {\n')
        for n, b in enumerate(chosen):
            t(f"        {{0x{b['pc']:04x}u, {b['pairs']}u, {b['cycles']}u, {n}u, 0x{b['sig']:016x}ull, 0x{b['wh']:016x}ull}},\n")
        t('    };\n')
        t(f'    const size_t kGeneratedBlockCount = {len(chosen)};\n')
    else:
        t('    const CompiledBlock kGeneratedBlocks[1] = {};\n    const size_t kGeneratedBlockCount = 0;\n')
    t('}\n')
    return chosen, stats


def merge(traces):
    """Blocks from several traces, merged per (pc, signature)."""
    merged = {}
    for path in traces:
        for b in parse(path):
            key = (b['pc'], b['sig'], b['wh'])
            a = merged.get(key)
            if a is None:
                merged[key] = b
                continue
            a['runs'] += b['runs']
            a['dead'] &= b['dead']
            a['idle'] &= b['idle']
            a['nosticky'] = a['nosticky'] and b['nosticky']
            a['unclean'] = a['unclean'] or b['unclean']
            a['varies'] = a['varies'] or b['varies']
            if not a['unclean'] and any(a[f] != b[f] for f in ('pairs', 'cycles', 'stalls', 'words', 'info', 'masks', 'xg')):
                a['varies'] = True
            a['reason'] |= b['reason']
            a['succ'] = sorted(set(a['succ']) | set(b['succ']))
    return list(merged.values())


def main():
    # Several traces may be given separated by commas.
    blocks = merge(sys.argv[1].split(','))
    min_runs = int(sys.argv[3]) if len(sys.argv) > 3 else 2
    with open(os.path.join(sys.argv[2], 'ps2_vu1_blocks_generated.inc'), 'w', encoding='utf-8', newline='\n') as inc, \
            open(os.path.join(sys.argv[2], 'ps2_vu1_blocks_table.cpp'), 'w', encoding='utf-8', newline='\n') as table:
        chosen, stats = emit(blocks, inc, table, min_runs)
    total = sum(b['cycles'] * b['runs'] for b in blocks)
    covered = sum(b['cycles'] * b['runs'] for b in chosen)
    print(f'blocks recorded={len(blocks)} emitted={len(chosen)} cycle coverage={100.0 * covered / max(total, 1):.1f}% '
          f'fallback upper={stats["upper_fallback"]} lower={stats["lower_fallback"]} chains={stats["chains"]} '
          f'static flags={stats["static_flag_blocks"]} vi={stats["static_vi_blocks"]}')


if __name__ == '__main__':
    main()
