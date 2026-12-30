#!/usr/bin/env python3
"""Makes src/lib/gs/gs_vk_move_spirv.h from src/lib/gs/gs_vk_move.hlsl with DXC (as gs_vk_shaders.py finds it).

    python tools/gs_vk_move_shader.py [--dxc <dxc.exe>] [--source <hlsl>] [--out <header>]
"""
import argparse, os, struct, subprocess, sys, tempfile

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
GS = os.path.join(os.path.dirname(HERE), "src", "lib", "gs")
FLAGS = ["-spirv", "-T", "cs_6_2", "-E", "main", "-HV", "2018", "-O3", "-fspv-target-env=vulkan1.3", "-fvk-use-dx-layout"]

ap = argparse.ArgumentParser()
ap.add_argument("--dxc")
ap.add_argument("--source", default=os.path.join(GS, "gs_vk_move.hlsl"))
ap.add_argument("--out", default=os.path.join(GS, "gs_vk_move_spirv.h"))
a = ap.parse_args()
if not a.dxc:
    import gs_vk_shaders
    a.dxc = gs_vk_shaders.find_dxc(None)
with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(a.out))) as tmp:
    spv = os.path.join(tmp, "move.spv")
    r = subprocess.run([a.dxc] + FLAGS + ["-Fo", spv, a.source], capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stdout + r.stderr)
    data = open(spv, "rb").read()
words = struct.unpack("<%dI" % (len(data) // 4), data)
lines = ["// Made by tools/gs_vk_move_shader.py from gs_vk_move.hlsl: do not edit.", "#pragma once", "#include <cstdint>", "", "namespace gsvk::spirv", "{",
         "alignas(4) constexpr uint32_t k_move[] = {"]
lines += [",".join("0x%x" % w for w in words[i:i + 16]) + "," for i in range(0, len(words), 16)]
with open(a.out, "w", newline="\n") as f:
    f.write("\n".join(lines + ["};", "}", ""]))
print("wrote", a.out, len(data), "bytes")
