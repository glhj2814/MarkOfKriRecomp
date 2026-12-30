#!/usr/bin/env python3
"""Makes src/lib/gs/gs_vk_rt_spirv.h from src/lib/gs/gs_vk_rt.hlsl. Run it after changing that file.

    python tools/gs_vk_rt_shaders.py [--dxc <dxc.exe>] [--source <hlsl>] [--out <header>]

DXC must be a build with SPIR-V code generation, see gs_vk_shaders.py.
"""
import argparse, glob, hashlib, os, struct, subprocess, sys, tempfile

RUNTIME = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FLAGS = ["-spirv", "-T", "cs_6_5", "-E", "main", "-HV", "2018", "-O3", "-fspv-target-env=vulkan1.3", "-fvk-use-dx-layout"]


def find_dxc(given):
    root = os.path.abspath(os.path.join(RUNTIME, "..", "..", ".."))
    tried = [given, os.environ.get("MOK_DXC"), os.path.join(os.environ.get("VULKAN_SDK", "?"), "Bin", "dxc.exe")]
    tried += glob.glob(os.path.join(root, "tools", "vk_sandbox", "build", "**", "_mok_dxc", "dxc_nuget", "build", "native", "bin", "x64", "dxc.exe"), recursive=True)
    for path in tried:
        if path and os.path.isfile(path):
            return path
    sys.exit("gs_vk_rt_shaders: no SPIR-V capable dxc.exe found; pass --dxc")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dxc")
    ap.add_argument("--source", default=os.path.join(RUNTIME, "src", "lib", "gs", "gs_vk_rt.hlsl"))
    ap.add_argument("--out", default=os.path.join(RUNTIME, "src", "lib", "gs", "gs_vk_rt_spirv.h"))
    a = ap.parse_args()
    dxc = find_dxc(a.dxc)
    key = hashlib.sha256(open(a.source, "rb").read().replace(b"\r\n", b"\n")).hexdigest()[:32]
    lines = ["// Made by tools/gs_vk_rt_shaders.py from gs_vk_rt.hlsl: do not edit.", "// source " + key, "// " + " ".join(FLAGS), "#pragma once",
             "#include <cstdint>", "", "namespace gsvk::rtspirv", "{"]
    with tempfile.TemporaryDirectory() as tmp:
        for name in ("trace", "shadow", "blur", "apply", "reflect", "compose"):
            spv = os.path.join(tmp, name + ".spv")
            r = subprocess.run([dxc] + FLAGS + ["-D", name.upper() + "=1", "-Fo", spv, a.source], capture_output=True, text=True)
            if r.returncode != 0:
                sys.exit("gs_vk_rt_shaders: %s\n%s%s" % (name, r.stdout, r.stderr))
            data = open(spv, "rb").read()
            words = struct.unpack("<%dI" % (len(data) // 4), data)
            lines.append("alignas(4) constexpr uint32_t k_%s[] = {" % name)
            lines += [",".join("0x%x" % w for w in words[i:i + 16]) + "," for i in range(0, len(words), 16)]
            lines.append("};")
            print("%-7s %6d bytes" % (name, len(data)))
    with open(a.out, "w", newline="\n") as f:
        f.write("\n".join(lines + ["}", ""]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
