"""Hand-assembled SPIR-V for the Vulkan presenter blit (no shader compiler needed at build time).

The Windows SDK dxc.exe has no SPIR-V codegen, so the default build embeds the SPIR-V produced by this
script (blit_spirv.h, committed next to it). It implements exactly shaders/blit.hlsl; when a SPIR-V capable
DXC is available (MOK_DXC_PATH / LunarG SDK), MokVulkan.cmake compiles blit.hlsl instead.

Run:  python -I gen_blit_spirv.py  ->  writes blit_spirv.h beside this script.

Push-constant block (48 bytes, all 4-byte members, matches mokvk::BlitPush in vk_blit.h):
  0 vec2 uvScale | 8 vec2 uvOffset | 16 vec2 uvClamp | 24 float mode | 28 float srgb
  32 float paperScale | 36 float peakRatio | 40 float knee | 44 float linearFilter
Descriptor set 0: binding 0 = combined image sampler (linear), binding 1 = same image, nearest sampler.
"""
import os
import struct

# ---- opcodes ----
OpExtInstImport, OpMemoryModel, OpEntryPoint, OpExecutionMode, OpCapability = 11, 14, 15, 16, 17
OpExtInst = 12
OpTypeVoid, OpTypeBool, OpTypeInt, OpTypeFloat, OpTypeVector = 19, 20, 21, 22, 23
OpTypeImage, OpTypeSampledImage, OpTypeStruct, OpTypePointer, OpTypeFunction = 25, 27, 30, 32, 33
OpConstant, OpConstantComposite = 43, 44
OpFunction, OpFunctionEnd, OpVariable, OpLoad, OpStore, OpAccessChain = 54, 56, 59, 61, 62, 65
OpDecorate, OpMemberDecorate = 71, 72
OpVectorShuffle, OpCompositeConstruct, OpCompositeExtract = 79, 80, 81
OpImageSampleExplicitLod = 88
OpConvertFToU, OpConvertUToF, OpConvertSToF = 109, 112, 111
OpFAdd, OpFSub, OpFMul, OpFDiv, OpVectorTimesScalar, OpDot = 129, 131, 133, 136, 142, 148
OpShiftRightLogical, OpShiftLeftLogical, OpBitwiseXor, OpBitwiseAnd, OpIAdd, OpIMul = 194, 196, 198, 199, 128, 132
OpLabel, OpReturn = 248, 253
# GLSL.std.450
G_Pow, G_FMin, G_FMax, G_FClamp, G_FMix, G_Step = 26, 37, 40, 43, 46, 48
# enums
SC_UniformConstant, SC_Input, SC_Output, SC_PushConstant, SC_Function = 0, 1, 3, 9, 7
DEC_Block, DEC_BuiltIn, DEC_Location, DEC_Binding, DEC_DescriptorSet, DEC_Offset = 2, 11, 30, 33, 34, 35
BI_Position, BI_FragCoord, BI_VertexIndex = 0, 15, 42


def string_words(s):
    b = s.encode("utf-8") + b"\0"
    b += b"\0" * ((4 - len(b) % 4) % 4)
    return list(struct.unpack("<%dI" % (len(b) // 4), b))


class Module:
    def __init__(self):
        self.next_id = 1
        self.sections = {k: [] for k in ("cap", "ext", "mem", "entry", "exec", "dec", "types", "func")}
        self.type_cache = {}
        self.const_cache = {}

    def id(self):
        i = self.next_id
        self.next_id += 1
        return i

    def emit(self, section, op, *operands):
        words = []
        for o in operands:
            if isinstance(o, str):
                words += string_words(o)
            elif isinstance(o, (list, tuple)):
                words += list(o)
            else:
                words.append(o)
        self.sections[section].append([((len(words) + 1) << 16) | op] + words)

    # types (deduplicated: SPIR-V forbids duplicate non-aggregate type declarations)
    def type(self, key, op, *operands):
        if key in self.type_cache:
            return self.type_cache[key]
        i = self.id()
        self.emit("types", op, i, *operands)
        self.type_cache[key] = i
        return i

    def void(self): return self.type("void", OpTypeVoid)
    def f32(self): return self.type("f32", OpTypeFloat, 32)
    def u32(self): return self.type("u32", OpTypeInt, 32, 0)
    def s32(self): return self.type("s32", OpTypeInt, 32, 1)
    def vec(self, n): return self.type("v%d" % n, OpTypeVector, self.f32(), n)
    def ptr(self, sc, t): return self.type(("ptr", sc, t), OpTypePointer, sc, t)
    def fn_void(self): return self.type("fnvoid", OpTypeFunction, self.void())

    def cf(self, v):
        key = ("f", v)
        if key not in self.const_cache:
            i = self.id()
            self.emit("types", OpConstant, self.f32(), i, struct.unpack("<I", struct.pack("<f", v))[0])
            self.const_cache[key] = i
        return self.const_cache[key]

    def cu(self, v):
        key = ("u", v)
        if key not in self.const_cache:
            i = self.id()
            self.emit("types", OpConstant, self.u32(), i, v)
            self.const_cache[key] = i
        return self.const_cache[key]

    def cs(self, v):
        key = ("s", v)
        if key not in self.const_cache:
            i = self.id()
            self.emit("types", OpConstant, self.s32(), i, v & 0xFFFFFFFF)
            self.const_cache[key] = i
        return self.const_cache[key]

    def cvec(self, *vals):
        key = ("v",) + vals
        if key not in self.const_cache:
            i = self.id()
            self.emit("types", OpConstantComposite, self.vec(len(vals)), i, [self.cf(v) for v in vals])
            self.const_cache[key] = i
        return self.const_cache[key]

    def var(self, sc, t, section="types"):
        i = self.id()
        self.emit(section, OpVariable, self.ptr(sc, t), i, sc)
        return i

    # instructions inside the function body
    def op(self, op, rtype, *operands):
        i = self.id()
        self.emit("func", op, rtype, i, *operands)
        return i

    def binary(self):
        words = []
        for k in ("cap", "ext", "mem", "entry", "exec", "dec", "types", "func"):
            for ins in self.sections[k]:
                words += ins
        return [0x07230203, 0x00010000, 0, self.next_id, 0] + words


def build_vs():
    m = Module()
    m.emit("cap", OpCapability, 1)  # Shader
    m.emit("mem", OpMemoryModel, 0, 1)  # Logical GLSL450
    v4, v2, f, s = m.vec(4), m.vec(2), m.f32(), m.s32()
    vid = m.var(SC_Input, s)
    pos = m.var(SC_Output, v4)
    uvo = m.var(SC_Output, v2)
    m.emit("dec", OpDecorate, vid, DEC_BuiltIn, BI_VertexIndex)
    m.emit("dec", OpDecorate, pos, DEC_BuiltIn, BI_Position)
    m.emit("dec", OpDecorate, uvo, DEC_Location, 0)
    main = m.id()
    m.emit("entry", OpEntryPoint, 0, main, "vs_main", vid, pos, uvo)
    m.emit("func", OpFunction, m.void(), main, 0, m.fn_void())
    m.emit("func", OpLabel, m.id())
    i = m.op(OpLoad, s, vid)
    sh = m.op(OpShiftLeftLogical, s, i, m.cs(1))
    tx = m.op(OpConvertSToF, f, m.op(OpBitwiseAnd, s, sh, m.cs(2)))
    ty = m.op(OpConvertSToF, f, m.op(OpBitwiseAnd, s, i, m.cs(2)))
    t = m.op(OpCompositeConstruct, v2, tx, ty)
    p2 = m.op(OpFSub, v2, m.op(OpVectorTimesScalar, v2, t, m.cf(2.0)), m.cvec(1.0, 1.0))
    px = m.op(OpCompositeExtract, f, p2, 0)
    py = m.op(OpCompositeExtract, f, p2, 1)
    m.emit("func", OpStore, pos, m.op(OpCompositeConstruct, v4, px, py, m.cf(0.0), m.cf(1.0)))
    m.emit("func", OpStore, uvo, t)
    m.emit("func", OpReturn)
    m.emit("func", OpFunctionEnd)
    return m.binary()


def build_ps():
    m = Module()
    m.emit("cap", OpCapability, 1)
    glsl = m.id()
    m.emit("ext", OpExtInstImport, glsl, "GLSL.std.450")
    m.emit("mem", OpMemoryModel, 0, 1)
    f, u, v2, v3, v4 = m.f32(), m.u32(), m.vec(2), m.vec(3), m.vec(4)
    img = m.type("img", OpTypeImage, f, 1, 0, 0, 0, 1, 0)  # 2D, sampled, unknown format
    simg = m.type("simg", OpTypeSampledImage, img)
    # push block
    pushT = m.type("push", OpTypeStruct, v2, v2, v2, f, f, f, f, f, f)
    m.emit("dec", OpDecorate, pushT, DEC_Block)
    for idx, off in enumerate((0, 8, 16, 24, 28, 32, 36, 40, 44)):
        m.emit("dec", OpMemberDecorate, pushT, idx, DEC_Offset, off)
    push = m.var(SC_PushConstant, pushT)
    texL = m.var(SC_UniformConstant, simg)
    texN = m.var(SC_UniformConstant, simg)
    m.emit("dec", OpDecorate, texL, DEC_DescriptorSet, 0)
    m.emit("dec", OpDecorate, texL, DEC_Binding, 0)
    m.emit("dec", OpDecorate, texN, DEC_DescriptorSet, 0)
    m.emit("dec", OpDecorate, texN, DEC_Binding, 1)
    fc = m.var(SC_Input, v4)
    uvi = m.var(SC_Input, v2)
    outc = m.var(SC_Output, v4)
    m.emit("dec", OpDecorate, fc, DEC_BuiltIn, BI_FragCoord)
    m.emit("dec", OpDecorate, uvi, DEC_Location, 0)
    m.emit("dec", OpDecorate, outc, DEC_Location, 0)
    main = m.id()
    m.emit("entry", OpEntryPoint, 4, main, "ps_main", fc, uvi, outc)
    m.emit("exec", OpExecutionMode, main, 7)  # OriginUpperLeft
    pv2, pf = m.ptr(SC_PushConstant, v2), m.ptr(SC_PushConstant, f)

    m.emit("func", OpFunction, m.void(), main, 0, m.fn_void())
    m.emit("func", OpLabel, m.id())

    def pcv(i, t, pt):
        return m.op(OpLoad, t, m.op(OpAccessChain, pt, push, m.cu(i)))

    def ext(t, inst, *args):
        return m.op(OpExtInst, t, glsl, inst, *args)

    def splat3(x):
        return m.op(OpCompositeConstruct, v3, x, x, x)

    uvScale, uvOffset, uvClamp = pcv(0, v2, pv2), pcv(1, v2, pv2), pcv(2, v2, pv2)
    mode, srgb, paper, peak, knee, linf = (pcv(i, f, pf) for i in range(3, 9))
    uv = m.op(OpLoad, v2, uvi)
    uv = ext(v2, G_FMin, m.op(OpFAdd, v2, m.op(OpFMul, v2, uv, uvScale), uvOffset), uvClamp)
    sl = m.op(OpImageSampleExplicitLod, v4, m.op(OpLoad, simg, texL), uv, 2, m.cf(0.0))  # Lod
    sn = m.op(OpImageSampleExplicitLod, v4, m.op(OpLoad, simg, texN), uv, 2, m.cf(0.0))
    cl = m.op(OpVectorShuffle, v3, sl, sl, 0, 1, 2)
    cn = m.op(OpVectorShuffle, v3, sn, sn, 0, 1, 2)
    c = ext(v3, G_FMix, cn, cl, splat3(linf))

    # 4x4 Bayer: 8*(a&1) + 4*(b&1) + 2*((a>>1)&1) + ((b>>1)&1), a = x^y, b = y  (x,y = fragcoord mod 4)
    fcv = m.op(OpLoad, v4, fc)
    xu = m.op(OpBitwiseAnd, u, m.op(OpConvertFToU, u, m.op(OpCompositeExtract, f, fcv, 0)), m.cu(3))
    yu = m.op(OpBitwiseAnd, u, m.op(OpConvertFToU, u, m.op(OpCompositeExtract, f, fcv, 1)), m.cu(3))
    a = m.op(OpBitwiseXor, u, xu, yu)
    t0 = m.op(OpIMul, u, m.op(OpBitwiseAnd, u, a, m.cu(1)), m.cu(8))
    t1 = m.op(OpIMul, u, m.op(OpBitwiseAnd, u, yu, m.cu(1)), m.cu(4))
    t2 = m.op(OpIMul, u, m.op(OpBitwiseAnd, u, m.op(OpShiftRightLogical, u, a, m.cu(1)), m.cu(1)), m.cu(2))
    t3 = m.op(OpBitwiseAnd, u, m.op(OpShiftRightLogical, u, yu, m.cu(1)), m.cu(1))
    bay = m.op(OpIAdd, u, m.op(OpIAdd, u, t0, t1), m.op(OpIAdd, u, t2, t3))
    bf = m.op(OpFDiv, f, m.op(OpFAdd, f, m.op(OpConvertUToF, f, bay), m.cf(0.5)), m.cf(16.0))
    dith = m.op(OpFDiv, f, m.op(OpFSub, f, bf, m.cf(0.5)), m.cf(255.0))
    ch = ext(v3, G_FClamp, m.op(OpFAdd, v3, c, splat3(dith)), m.cvec(0.0, 0.0, 0.0), m.cvec(1.0, 1.0, 1.0))

    lo = m.op(OpVectorTimesScalar, v3, ch, m.cf(1.0 / 12.92))
    hi = ext(v3, G_Pow, m.op(OpVectorTimesScalar, v3, m.op(OpFAdd, v3, ch, m.cvec(0.055, 0.055, 0.055)), m.cf(1.0 / 1.055)),
             m.cvec(2.4, 2.4, 2.4))
    linS = ext(v3, G_FMix, lo, hi, ext(v3, G_Step, m.cvec(0.04045, 0.04045, 0.04045), ch))
    linG = ext(v3, G_Pow, ch, m.cvec(2.2, 2.2, 2.2))
    lin = ext(v3, G_FMix, linG, linS, splat3(srgb))
    y = m.op(OpDot, f, lin, m.cvec(0.2126, 0.7152, 0.0722))
    tt = ext(f, G_FClamp, m.op(OpFDiv, f, m.op(OpFSub, f, y, knee), m.op(OpFSub, f, m.cf(1.0), knee)), m.cf(0.0), m.cf(1.0))
    gain = m.op(OpFAdd, f, m.cf(1.0), m.op(OpFMul, f, m.op(OpFSub, f, peak, m.cf(1.0)), m.op(OpFMul, f, tt, tt)))
    o = m.op(OpVectorTimesScalar, v3, lin, gain)
    ox, oy, oz = (m.op(OpCompositeExtract, f, o, k) for k in range(3))
    mx = ext(f, G_FMax, ext(f, G_FMax, ox, oy), ext(f, G_FMax, oz, m.cf(1e-6)))
    o = m.op(OpVectorTimesScalar, v3, o, ext(f, G_FMin, m.cf(1.0), m.op(OpFDiv, f, peak, mx)))
    h = m.op(OpVectorTimesScalar, v3, o, paper)

    res = ext(v3, G_FMix, c, h, splat3(mode))
    rx, ry, rz = (m.op(OpCompositeExtract, f, res, k) for k in range(3))
    m.emit("func", OpStore, outc, m.op(OpCompositeConstruct, v4, rx, ry, rz, m.cf(1.0)))
    m.emit("func", OpReturn)
    m.emit("func", OpFunctionEnd)
    return m.binary()


def c_array(name, words):
    lines = []
    for i in range(0, len(words), 8):
        lines.append("    " + ", ".join("0x%08xu" % w for w in words[i:i + 8]) + ",")
    return "static const uint32_t %s[] = {\n%s\n};\n" % (name, "\n".join(lines))


if __name__ == "__main__":
    here = os.path.dirname(os.path.abspath(__file__))
    out = os.path.join(here, "blit_spirv.h")
    with open(out, "w", newline="\n") as fh:
        fh.write("// Generated by gen_blit_spirv.py - do not edit. Hand-assembled SPIR-V equivalent of blit.hlsl.\n")
        fh.write("#pragma once\n#include <cstdint>\n")
        fh.write(c_array("kMokVkBlitVs", build_vs()))
        fh.write(c_array("kMokVkBlitPs", build_ps()))
    print("wrote", out)
