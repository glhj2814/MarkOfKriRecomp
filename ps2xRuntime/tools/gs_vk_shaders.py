#!/usr/bin/env python3
"""Makes src/lib/gs/gs_vk_spirv.h: the GS rasterizer's compute shaders as SPIR-V.

The shader source is the HLSL embedded in src/lib/gs/gs_gpu_raster.cpp (the Direct3D 11 renderer) and nothing else:
this script takes the string literals out of that file, puts them together as ShaderBytecode() does, swaps the
constant buffer for specialisation/push constants (the only textual change), and compiles them with DXC. The sharp
shaders go through the Direct3D compiler first, so that both renderers round alike (see gs_vk_fxc.py). Run it again
after every change to those shaders; `--check` only tells whether the header is up to date (exit code 1: it is not).

    python tools/gs_vk_shaders.py [--dxc <dxc.exe>] [--check] [--fxc-cache <folder>] [--keep <folder>] [--out <header>]

DXC must be a build with SPIR-V code generation (Vulkan SDK, a DirectXShaderCompiler release, or the
Microsoft.Direct3D.DXC NuGet package that MokShaders.cmake fetches). The Windows SDK's dxc.exe has none.
"""
import argparse, glob, hashlib, os, re, struct, subprocess, sys, tempfile

sys.dont_write_bytecode = True
import gs_vk_fxc

HERE = os.path.dirname(os.path.abspath(__file__))
RUNTIME = os.path.dirname(HERE)
SOURCE = os.path.join(RUNTIME, "src", "lib", "gs", "gs_gpu_raster.cpp")
HEADER = os.path.join(RUNTIME, "src", "lib", "gs", "gs_vk_spirv.h")

# name, prelude, extra defines
VARIANTS = [
    ("native", "kPreludeNative", ""),
    ("sharp", "kPreludeShadow", ""),
    ("resolve_buffer", "kPreludeResolve", ""),
    ("resolve_image", "kPreludeResolve", "#define RESOLVE_TEX 1\n"),
    ("sharp_aniso", "kPreludeShadow", "#define ANISO 1\n"),
    ("fast", "kPreludeShadow", "#define FAST 1\n"),
    ("fast_aniso", "kPreludeShadow", "#define FAST 1\n#define ANISO 1\n"),
    ("fast_picture", "kPreludeShadow", "#define FAST 1\n#define PICTURE 1\n"),
]
# No -denorm: NVIDIA offers no control over single-precision denormals, so a module asking for one would not load there.
FLAGS = ["-spirv", "-T", "cs_6_2", "-E", "main", "-HV", "2018", "-O3", "-fspv-target-env=vulkan1.3",
         "-fvk-use-dx-layout", "-fvk-u-shift", "10", "0"]

# The sharp shaders are not strict in Direct3D either: beyond the fused operations its compiler chose, the driver may fuse
# more. Given the same instructions, NVIDIA's Vulkan and Direct3D drivers fuse the same ones; strict ("-Gis") changes the
# last bit of about 1 pixel in 100,000.
SHARP_FLAGS = os.environ.get("MOK_SHARP_FLAGS", "").split()

SHARP_CB = "cbuffer HiRes : register(b0) { uint g_scale; uint g_aniso; uint2 g_pad; };"
SHARP_VK = ("[[vk::constant_id(0)]] const uint g_scale = 4u;\n"
            "struct HiResPush { uint aniso; };\n[[vk::push_constant]] HiResPush g_push;\n#define g_aniso (g_push.aniso)")
RESOLVE_CB = "cbuffer HiRes : register(b0) { uint g_scale; uint3 g_pad; uint4 g_res; uint4 g_res2; };"
RESOLVE_VK = ("struct HiResPush { uint scale; uint pad0; uint pad1; uint pad2; uint4 res; uint4 res2; };\n"
              "[[vk::push_constant]] HiResPush g_push;\n#define g_scale (g_push.scale)\n#define g_res (g_push.res)\n#define g_res2 (g_push.res2)")
IMAGE = "RWTexture2D<unorm float4> g_outTex"
IMAGE_VK = "[[vk::image_format(\"rgba8\")]] RWTexture2D<unorm float4> g_outTex"


def once(text, old, new):
    if text.count(old) != 1:
        sys.exit("gs_vk_shaders: the shader source changed shape: %r found %d times" % (old[:60], text.count(old)))
    return text.replace(old, new)


def sources():
    code = open(SOURCE, encoding="utf-8").read().replace("\r\n", "\n")

    def literal(name):
        # One string may be written as several adjacent literals (Visual Studio 2022 limits each to 16380 bytes).
        m = re.search(r'const char \*const ' + name + r' = ((?:R"HLSL\(.*?\)HLSL"(?:[ \t]*//[^\n]*)?\s*)+);', code, re.S)
        if not m:
            sys.exit("gs_vk_shaders: %s not found in %s" % (name, SOURCE))
        return "".join(re.findall(r'R"HLSL\((.*?)\)HLSL"', m.group(1), re.S))

    body = literal("kShaderPart1") + literal("kShaderPart2") + literal("kShaderPart3")
    plain = body
    body = once(body, IMAGE, IMAGE_VK)
    out = []
    for name, prelude, defines in VARIANTS:
        text = literal(prelude)
        if prelude == "kPreludeShadow":
            once(text, SHARP_CB, "")
            out.append((name, defines + text + plain))
            continue
        elif prelude == "kPreludeResolve":
            text = once(text, RESOLVE_CB, RESOLVE_VK)
        out.append((name, defines + text + body))
    return out


def find_dxc(given):
    root = os.path.abspath(os.path.join(RUNTIME, "..", "..", ".."))
    tried = [given, os.environ.get("MOK_DXC"), os.path.join(os.environ.get("VULKAN_SDK", "?"), "Bin", "dxc.exe")]
    tried += glob.glob(os.path.join(root, "tools", "vk_sandbox", "build", "**", "_mok_dxc", "dxc_nuget", "build", "native", "bin", "x64", "dxc.exe"), recursive=True)
    for path in tried:
        if path and os.path.isfile(path):
            return path
    sys.exit("gs_vk_shaders: no SPIR-V capable dxc.exe found; pass --dxc")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dxc")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--fxc-cache", help="folder with gs_gpu_raster_*.cso files, as the game keeps them beside its exe")
    ap.add_argument("--keep")
    ap.add_argument("--out", default=HEADER)
    args = ap.parse_args()
    shaders = sources()
    key = hashlib.sha256(("\0".join(s for _, s in shaders) + "\0" + " ".join(FLAGS + SHARP_FLAGS) + "\0" + open(gs_vk_fxc.__file__, encoding="utf-8").read()).encode()).hexdigest()[:32]
    if args.check:
        old = open(args.out).read(600) if os.path.isfile(args.out) else ""
        ok = key in old
        print("gs_vk_shaders: %s is %s" % (args.out, "up to date" if ok else "OUT OF DATE"))
        return 0 if ok else 1
    dxc = find_dxc(args.dxc)
    version = subprocess.run([dxc, "--version"], capture_output=True, text=True).stdout.strip()
    lines = ["// Made by tools/gs_vk_shaders.py from the HLSL in gs_gpu_raster.cpp: do not edit.",
             "// source " + key, "// " + version, "// " + " ".join(FLAGS), "#pragma once", "#include <cstdint>", "", "namespace gsvk::spirv", "{",
             'constexpr char kSourceKey[] = "%s";' % key]
    with tempfile.TemporaryDirectory() as tmp:
        folder = args.keep or tmp
        os.makedirs(folder, exist_ok=True)
        for name, text in shaders:
            sharp = name.startswith(("sharp", "fast"))
            if sharp:
                text = gs_vk_fxc.translate(text, args.fxc_cache, SHARP_VK)
            hlsl, spv = os.path.join(folder, name + ".hlsl"), os.path.join(folder, name + ".spv")
            with open(hlsl, "w", newline="\n") as f:
                f.write(text)
            r = subprocess.run([dxc] + FLAGS + (SHARP_FLAGS if sharp else []) + ["-Fo", spv, hlsl], capture_output=True, text=True)
            if r.returncode != 0:
                sys.exit("gs_vk_shaders: %s\n%s%s" % (name, r.stdout, r.stderr))
            data = open(spv, "rb").read()
            words = struct.unpack("<%dI" % (len(data) // 4), data)
            lines.append("alignas(4) constexpr uint32_t k_%s[] = {" % name)
            for i in range(0, len(words), 16):
                lines.append(",".join("0x%x" % w for w in words[i:i + 16]) + ",")
            lines.append("};")
            print("%-16s %7d bytes" % (name, len(data)))
    lines += ["}", ""]
    with open(args.out, "w", newline="\n") as f:
        f.write("\n".join(lines))
    print("wrote", args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
