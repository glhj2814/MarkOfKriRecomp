"""Used by gs_vk_shaders.py: the bytecode the Direct3D compiler makes from a shader, written out again as HLSL.

The sharp shaders leave the choice of fused multiply-adds, reordered sums and the like to the compiler, so two compilers
give pictures that differ in the last bit. To draw exactly the same picture, the Vulkan shaders start from the choices
the Direct3D compiler made: its bytecode is translated one instruction at a time and only then compiled to SPIR-V.
Only what these shaders use is covered; anything else stops the script.
"""
import ctypes, os, re, sys


class _Blob:
    def __init__(self, p):
        table = ctypes.cast(ctypes.cast(p, ctypes.POINTER(ctypes.c_void_p))[0], ctypes.POINTER(ctypes.c_void_p))
        at = ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)(table[3])(p)
        size = ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)(table[4])(p)
        self.data = ctypes.string_at(at, size)


def bytecode(source, cache):
    """As ShaderBytecode() in gs_gpu_raster.cpp, from its cache folder when it is there (compiling takes minutes)."""
    raw = source.encode()
    h = 1469598103934665603
    for c in raw:
        h = ((h ^ c) * 1099511628211) & (2 ** 64 - 1)
    path = os.path.join(cache, "gs_gpu_raster_%016x.cso" % h) if cache else ""
    if path and os.path.isfile(path):
        return open(path, "rb").read()
    print("compiling with the Direct3D compiler, this takes minutes ...", flush=True)
    code, err = ctypes.c_void_p(), ctypes.c_void_p()
    hr = ctypes.WinDLL("d3dcompiler_47.dll").D3DCompile(raw, ctypes.c_size_t(len(raw)), b"gs", None, None, b"main", b"cs_5_0",
                                                        1 << 15, 0, ctypes.byref(code), ctypes.byref(err))
    if hr:
        sys.exit(_Blob(err).data.decode())
    data = _Blob(code).data
    if path:
        open(path, "wb").write(data)
    return data


def disassemble(data):
    out = ctypes.c_void_p()
    hexLiterals = 0x80  # D3D_DISASM_PRINT_HEX_LITERALS: decimal ones are rounded to six places
    if ctypes.WinDLL("d3dcompiler_47.dll").D3DDisassemble(data, ctypes.c_size_t(len(data)), hexLiterals, None, ctypes.byref(out)):
        sys.exit("gs_vk_fxc: cannot disassemble")
    return _Blob(out).data.decode().rstrip("\0")


XYZW = "xyzw"
FLOAT2 = {"add": "{0} + {1}", "mul": "{0} * {1}", "div": "{0} / {1}", "min": "min({0}, {1})", "max": "max({0}, {1})",
          "mad": "mad({0}, {1}, {2})", "mad_sat": "saturate(mad({0}, {1}, {2}))", "sqrt": "sqrt({0})",
          "round_ni": "floor({0})", "round_pi": "ceil({0})", "round_z": "trunc({0})"}
UINT = {"iadd": "{0} + {1}", "imad": "{0} * {1} + {2}", "and": "{0} & {1}", "or": "{0} | {1}", "xor": "{0} ^ {1}", "not": "~{0}",
        "ineg": "0u - {0}", "ishl": "{0} << ({1} & 31u)", "ushr": "{0} >> ({1} & 31u)", "umin": "min({0}, {1})", "umax": "max({0}, {1})",
        "firstbit_lo": "firstbitlow({0})", "mov": "{0}"}
SINT = {"imin": "min({0}, {1})", "imax": "max({0}, {1})", "ishr": "{0} >> ({1} & 31)"}
COMPARE = {"lt": ("f", "<"), "ge": ("f", ">="), "eq": ("f", "=="), "ne": ("f", "!="), "ilt": ("i", "<"), "ige": ("i", ">="),
           "ieq": ("u", "=="), "ine": ("u", "!="), "ult": ("u", "<"), "uge": ("u", ">=")}
CONVERT = {"ftoi": ("f", "asuint((int{n}){0})"), "ftou": ("f", "(uint{n}){0}"), "itof": ("i", "asuint((float{n}){0})"),
           "utof": ("u", "asuint((float{n}){0})")}


def split(text):
    parts, depth, cur = [], 0, ""
    for c in text:
        depth += (c in "([") - (c in ")]")
        if c == "," and depth == 0:
            parts.append(cur.strip())
            cur = ""
        else:
            cur += c
    return parts + [cur.strip()] if cur.strip() else parts


def number(t):
    t = t.strip()
    if re.fullmatch(r"-?(0x[0-9a-fA-F]+|\d+)", t):
        return int(t, 0) & 0xFFFFFFFF
    sys.exit("gs_vk_fxc: literal %s" % t)


class Translator:
    def __init__(self, resources):
        self.resources = resources  # "t0" -> name declared by the caller's prologue
        self.stride = {}
        self.shared = {}
        self.out = []

    def base(self, name):
        if name == "vThreadGroupID":
            return "groupId"
        if name == "vThreadIDInGroup":
            return "threadId"
        m = re.fullmatch(r"cb0\[0\]", name)
        if m:
            return "cb"
        m = re.fullmatch(r"icb\[(r\d+)\.([xyzw]) \+ 0\]", name)
        if m:
            return "ICB[%s.%s]" % m.groups()
        if re.fullmatch(r"r\d+", name):
            return name
        sys.exit("gs_vk_fxc: operand %s" % name)

    def source(self, text, comps, kind):
        """The operand's components for these destination components, as uint (u), int (i) or float (f)."""
        text = text.strip()
        neg = text.startswith("-") and not re.match(r"-\d", text)
        if neg:
            text = text[1:]
        absolute = text.startswith("|")
        if absolute:
            text = text.strip("|")
        n = len(comps)
        if text.startswith("l("):
            v = [number(x) for x in text[2:-1].split(",")]
            v = [v[0] if len(v) == 1 else v[XYZW.index(c)] for c in comps]
            e = "uint%d(%s)" % (n, ", ".join("0x%xu" % x for x in v)) if n > 1 else "0x%xu" % v[0]
        else:
            m = re.fullmatch(r"(.*)\.([xyzw]+)", text)
            if not m:
                sys.exit("gs_vk_fxc: operand %s" % text)
            sw = m.group(2)
            e = self.base(m.group(1)) + "." + "".join(sw[0] if len(sw) == 1 else sw[XYZW.index(c)] for c in comps)
        if kind != "u":
            e = {"f": "asfloat(%s)", "i": "asint(%s)"}[kind] % e
        if absolute:
            e = "abs(%s)" % e
        if neg:
            e = "(0u - %s)" % e if kind == "u" else "(-%s)" % e
        return e

    @staticmethod
    def dest(text):
        m = re.fullmatch(r"(r\d+)\.([xyzw]+)", text)
        if not m:
            sys.exit("gs_vk_fxc: destination %s" % text)
        return m.group(1), m.group(2)

    def scalar(self, text):
        return self.source(text, "x", "u")

    def load(self, ops):
        reg, comps = self.dest(ops[0])
        name, sw = ops[-1].split(".")
        picks = [XYZW.index(sw[0] if len(sw) == 1 else sw[XYZW.index(c)]) for c in comps]
        at = self.scalar(ops[1])
        if len(ops) == 3:  # raw: a byte address
            words = ["%s.Load(%s%s)" % (self.resources[name], at, " + %du" % (p * 4) if p else "") for p in picks]
        elif name in self.shared:
            words = ["%s[%s]%s" % (name, at, "" if self.shared[name] == 4 else "." + XYZW[p]) for p in picks]
            if self.scalar(ops[2]) != "0x0u":
                sys.exit("gs_vk_fxc: offset into groupshared memory")
        else:
            res, off, stride = self.resources[name], self.scalar(ops[2]), self.stride[name]
            if stride == 4:
                words = ["%s[%s]" % (res, at)] * len(picks)
            elif off.startswith("0x"):
                words = ["%s[%s].v[%d].%s" % (res, at, (int(off[:-1], 16) + p * 4) >> 4, XYZW[((int(off[:-1], 16) >> 2) + p) & 3]) for p in picks]
            else:
                words = ["%s[%s].v[(%s + %du) >> 4][((%s >> 2) + %du) & 3u]" % (res, at, off, p * 4, off, p) for p in picks]
        self.out.append("%s.%s = uint%d(%s);" % (reg, comps, len(comps), ", ".join(words)))

    def line(self, op, ops):
        o = self.out
        if op in ("ret",):
            return
        if op == "loop":
            return o.append("[loop] while (true) {")
        if op in ("endloop", "endif", "endswitch"):
            return o.append("}")
        if op == "else":
            return o.append("} else {")
        if op in ("break", "continue"):
            return o.append(op + ";")
        if op in ("if_nz", "if_z", "breakc_nz", "breakc_z"):
            test = "(%s %s 0u)" % (self.scalar(ops[0]), "!=" if op.endswith("nz") else "==")
            return o.append(("[branch] if %s {" if op.startswith("if") else "if %s break;") % test)
        if op == "switch":
            return o.append("switch (%s) {" % self.scalar(ops[0]))
        if op == "case":
            return o.append("case %s:" % self.scalar(ops[0]))
        if op == "default":
            return o.append("default:")
        if op == "sync_g_t":
            return o.append("GroupMemoryBarrierWithGroupSync();")
        if op.startswith("ld_"):
            return self.load(ops)
        if op == "store_raw":
            if not ops[0].endswith(".x"):
                sys.exit("gs_vk_fxc: wide store")
            return o.append("%s.Store(%s, %s);" % (self.resources[ops[0][:-2]], self.scalar(ops[1]), self.scalar(ops[2])))
        if op == "store_structured":
            name, mask = ops[0].split(".")
            self_off = self.scalar(ops[2])
            if self_off != "0x0u":
                sys.exit("gs_vk_fxc: offset into groupshared memory")
            return o.append("%s[%s]%s = %s;" % (name, self.scalar(ops[1]), "" if self.shared[name] == 4 else "." + mask,
                                               self.source(ops[3], mask if self.shared[name] != 4 else "x", "u")))
        if op in ("atomic_or", "atomic_and", "atomic_xor", "atomic_iadd", "atomic_umax"):
            call = {"atomic_or": "InterlockedOr", "atomic_and": "InterlockedAnd", "atomic_xor": "InterlockedXor", "atomic_iadd": "InterlockedAdd", "atomic_umax": "InterlockedMax"}[op]
            if ops[0] in self.shared:
                return o.append("%s(%s[%s], %s);" % (call, ops[0], self.scalar(ops[1]), self.scalar(ops[2])))
            return o.append("%s.%s(%s, %s);" % (self.resources[ops[0]], call, self.scalar(ops[1]), self.scalar(ops[2])))
        if op == "udiv":
            todo = []
            for d, sign in ((ops[0], "/"), (ops[1], "%")):
                if d != "null":
                    reg, comps = self.dest(d)
                    todo.append((reg, comps, "%s %s %s" % (self.source(ops[2], comps, "u"), sign, self.source(ops[3], comps, "u"))))
            if len(todo) == 1:
                return o.append("%s.%s = %s;" % todo[0])
            o.append("{ uint%d q = %s; uint%d m = %s; %s.%s = q; %s.%s = m; }" % (
                len(todo[0][1]), todo[0][2], len(todo[1][1]), todo[1][2], todo[0][0], todo[0][1], todo[1][0], todo[1][1]))
            return
        if op == "imul":
            if ops[0] != "null":
                sys.exit("gs_vk_fxc: high half of a product")
            reg, comps = self.dest(ops[1])
            return o.append("%s.%s = %s * %s;" % (reg, comps, self.source(ops[2], comps, "u"), self.source(ops[3], comps, "u")))
        reg, comps = self.dest(ops[0])
        n = len(comps)
        size = str(n) if n > 1 else ""
        args = ops[1:]
        if op in FLOAT2:
            e = "asuint(%s)" % FLOAT2[op].format(*[self.source(a, comps, "f") for a in args])
        elif op in ("dp2", "dp3", "dp4"):
            width = XYZW[:int(op[2])]
            e = "asuint(dot(%s, %s))" % (self.source(args[0], width, "f"), self.source(args[1], width, "f"))
            if n != 1:
                e = "(%s).%s" % (e, "x" * n)
        elif op in UINT and not (op == "mov" and re.search(r"[|]|^-[a-z|]", args[0])):
            e = UINT[op].format(*[self.source(a, comps, "u") for a in args])
        elif op == "mov":
            e = "asuint(%s)" % self.source(args[0], comps, "f")
        elif op in SINT:
            e = "asuint(%s)" % SINT[op].format(*[self.source(a, comps, "i") for a in args])
        elif op in COMPARE:
            kind, sign = COMPARE[op]
            e = "(%s %s %s) ? (uint%s)0xffffffffu : (uint%s)0u" % (self.source(args[0], comps, kind), sign, self.source(args[1], comps, kind), size, size)
        elif op in CONVERT:
            kind, form = CONVERT[op]
            e = form.format(self.source(args[0], comps, kind), n=size)
        elif op == "movc":
            kinds = ["f" if re.match(r"-[a-z|]|\|", a) else "u" for a in args[1:]]  # a sign on a moved value is a float's
            v = [("asuint(%s)" if k == "f" else "%s") % self.source(a, comps, k) for a, k in zip(args[1:], kinds)]
            e = "(%s != 0u) ? %s : %s" % (self.source(args[0], comps, "u"), v[0], v[1])
        elif op in ("ubfe", "bfi"):
            w, at, bits = [self.source(a, comps, "u") for a in args[:3]]  # both use the low five bits of width and position
            ones = "((1u << (%s & 31u)) - 1u)" % w
            if op == "ubfe":
                e = "(%s >> (%s & 31u)) & %s" % (bits, at, ones)
            else:
                mask = "(%s << (%s & 31u))" % (ones, at)
                e = "((%s << (%s & 31u)) & %s) | (%s & ~%s)" % (bits, at, mask, self.source(args[3], comps, "u"), mask)
        else:
            sys.exit("gs_vk_fxc: instruction %s" % op)
        o.append("%s.%s = %s;" % (reg, comps, e))

    def run(self, text):
        temps, group, icb = 0, None, []
        text = re.sub(r"dcl_immediateConstantBuffer \{(.*?)\} \}", lambda m: "dcl_icb " + m.group(1).replace("\n", " ") + "}", text, flags=re.S)
        for line in text.splitlines():
            line = re.sub(r"^\s*(\d+:)?\s*", "", line.split("//")[0]).rstrip()
            if not line or line == "cs_5_0":
                continue
            op, _, rest = line.partition(" ")
            if op == "dcl_icb":
                rows = re.findall(r"\{([^{}]*)\}", rest)
                for r in rows:
                    v = []
                    for x in r.split(","):
                        x = x.strip()
                        if x not in ("0", "1.000000", "0x00000000", "0x3f800000"):
                            sys.exit("gs_vk_fxc: constant table value %s" % x)
                        v.append("0u" if x in ("0", "0x00000000") else "0x3f800000u")
                    icb.append("uint4(%s)" % ", ".join(v))
            elif op == "dcl_resource_structured":
                name, stride = rest.split(", ")
                self.stride[name] = int(stride)
            elif op == "dcl_tgsm_structured":
                name, stride, count = rest.split(", ")
                self.shared[name] = int(stride)
                self.out.insert(0, "groupshared uint%s %s[%s];" % ("" if stride == "4" else "4", name, count))
            elif op == "dcl_temps":
                temps = int(rest)
            elif op == "dcl_thread_group":
                group = rest
            elif op.startswith("dcl_"):
                continue
            else:
                if group:
                    self.out += ["[numthreads(%s)]" % group,
                                 "void main(uint3 groupId : SV_GroupID, uint3 threadId : SV_GroupThreadID)", "{",
                                 "const uint4 cb = uint4(g_scale, g_aniso, 0u, 0u);"] + ["uint4 r%d = (uint4)0;" % i for i in range(temps)]
                    group = None
                head = re.match(r"([a-z_0-9]+)(\s*\[precise[^\]]*\])?((\([^)]*\))*)\s*(.*)", line)
                self.line(head.group(1), split(head.group(5)))
        out = ["struct Words%d { uint4 v[%d]; };" % (s, s // 16) for s in sorted(set(self.stride.values())) if s > 4]
        for name, stride in sorted(self.stride.items()):
            out.append("StructuredBuffer<%s> %s : register(%s);" % ("uint" if stride == 4 else "Words%d" % stride, self.resources[name], name))
        for name in ("t0", "t6"):
            out.append("ByteAddressBuffer %s : register(%s);" % (self.resources[name], name))
        out.append("RWByteAddressBuffer %s : register(u0);" % self.resources["u0"])
        if icb:
            out.append("static const uint4 ICB[%d] = { %s };" % (len(icb), ", ".join(icb)))
        return "\n".join(out + self.out + ["}", ""])


def translate(source, cache, constants):
    names = {"t0": "g_swz", "t1": "g_prims", "t2": "g_states", "t3": "g_clut", "t4": "g_tiles", "t5": "g_tilePrims", "t6": "g_cpuMem", "u0": "g_vram"}
    return constants + "\n" + Translator(names).run(disassemble(bytecode(source, cache)))
