# Third-party notices

The project as a whole is distributed under the GNU General Public License v3.0 (see [LICENSE.md](LICENSE.md)),
inherited from PS2Recomp.

| Component | Where | Licence | Notes |
|---|---|---|---|
| PS2Recomp (ran-j and contributors) | whole tree (`ps2xRecomp`, `ps2xRuntime`, `ps2xIOP`, `ps2xAnalyzer`, `ps2xTest`) | GPL-3.0 | upstream https://github.com/ran-j/PS2Recomp ; our modifications are GPL-3.0 too. LICENSE file is upstream's. |
| raylib 5.5 | fetched at build time | zlib/libpng | https://github.com/raysan5/raylib ; statically linked. Pulls GLFW (zlib/libpng) and others listed in raylib's own licence. |
| Dear ImGui v1.92.7-docking | fetched at build time (launcher and debug UI) | MIT | (c) Omar Cornut |
| rlImGui | fetched at build time (debug UI only) | zlib/libpng | raylib-extras |
| SMAA 1x (AreaTex.h, SearchTex.h, SMAA.hlsl, smaa_glsl.inc) | `ps2xRuntime/third_party/smaa/` | MIT | (c) 2013 Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro, Diego Gutierrez. Licence text is in `third_party/smaa/LICENSE.txt` and must be kept. |
| FidelityFX CAS (AMD) | `ps2xRuntime/src/lib/mok_pc_settings.cpp`, `ps2xRuntime/shaders/present/` | MIT | a port of the original; text in `licenses/` |
| FidelityFX SDK 1.1.4 (AMD), parts for frame generation | `ps2xRuntime/third_party/fidelityfx/` | MIT | (c) 2024 Advanced Micro Devices, Inc. Licence text beside it (`LICENSE.txt`) must be kept. `mok_ffx_shaders.h` holds its shaders, compiled. |
| Shojumaru font (Astigmatic) | `launcher/assets/` | SIL OFL 1.1 | built into the launcher; licence text `Shojumaru-OFL.txt` beside it must be kept |
| FFmpeg n7.1 (libavcodec, libavformat, libavutil, libswresample, libswscale) | prebuilt LGPL shared build fetched from System233/ffmpeg-msvc-prebuilt; DLLs copied next to the exe | LGPL-2.1-or-later | Dynamically linked. Binary releases must ship the LGPL text, a link to the FFmpeg source and the build's source offer. The DLLs themselves report "LGPL version 2.1 or later". Built from FFmpeg commit b08d796 plus a one-line patch. |
| Other libraries in the FFmpeg prebuilt (SDL2, OpenEXR, Imath, libdeflate, libjxl, brotli, Highway, skcms, libwebp, libvpx, libass, FriBidi, FreeType, HarfBuzz, zlib) | DLLs copied next to the exe, or linked into FFmpeg's DLLs | see `licenses/ffmpeg-dll-*` | present in build output only, not redistributed. FriBidi is LGPL 2.1 and linked statically into avfilter. |
| LLVM: clang and lld-link | in the installer only (`installer/`), unmodified official build | Apache-2.0 WITH LLVM-exception | https://llvm.org ; compiles the game code on the player's PC |
| Python, embeddable package | in the installer only, unmodified | PSF-2.0 | https://www.python.org ; runs `mokbuild.py` and `byog.py` |
| NSIS | makes the installer; its start-up code is part of it | zlib/libpng | https://nsis.sourceforge.io |
| Microsoft Visual C++ runtime | in the installer only (msvcp140, vcruntime140, vcruntime140_1) | Microsoft redistributable | next to the programs |
| Microsoft DirectX 11 / DXGI / D3DCompiler | Windows system components | Windows SDK licence | linked, not redistributed |
| NVIDIA NV_DX_interop2 | OpenGL extension used at runtime | n/a | no code redistributed |
| Vulkan-Headers, volk, Vulkan Memory Allocator | fetched at build time (Vulkan renderer) | Apache-2.0 / MIT, MIT, MIT | texts in `licenses/` |
| DirectX Shader Compiler | fetched at build time if no suitable `dxc` is found | LLVM (NCSA) and Microsoft terms | build tool only, not redistributed |
| `ps2xAnalyzer/include/ps2recomp/sce_symbol_database_data.h` | upstream (12 MB) | GPL-3.0 (upstream) | contains SDK symbol names (not code); upstream accepted |
| Ghidra EmotionEngine Reloaded (not included) | referenced in docs only | Apache-2.0 | https://github.com/chaoticgd/ghidra-emotionengine-reloaded (do not vendor) |
| PCSX2 (reference only, no code copied) | n/a | GPL-3.0 | used as a behavioural reference; the 16:9 patch values come from PCSX2's published widescreen patch, whose file names no author (see CREDITS.md) |

## Game content

The Mark of Kri (c) Sony Computer Entertainment America / San Diego Studio. No game content is included.
