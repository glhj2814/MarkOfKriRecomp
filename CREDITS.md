# Credits

## The game

**The Mark of Kri** was made by Sony Computer Entertainment America's San Diego studio. All rights stay with
their owners. Nothing from the game is included in this repository.

## Foundation: PS2Recomp (the recompiler and translation layer)

[PS2Recomp](https://github.com/ran-j/PS2Recomp) by **ran-j** and contributors, GNU GPL v3. The recompiler that
translates the game's MIPS code to C++, the analyzer, the runtime, the I/O processor emulation and the tests come
from it; this port is a modified version.

Authors in the PS2Recomp history this port started from: Ran-j (Ranieri), Antonio Guastella,
Shane Michael Mathews, Joshua T. Fisher, DanielSvoboda, M. Sami Gürpınar, tealalchemist, Sinan, Aslan Hud,
roby65, drako, Salman Chishti, Jeffrey Shulkin, Enrique Martinez, neurocontrarian, gustavoauneth, Vova Vovchok,
TH3BACKLOG, Lucas Ribeiro, Louis-Philippe Le Sieur, Hekel1989, Edgar Jr San Martin, David Alen.

- [N64Recomp](https://github.com/N64Recomp/N64Recomp): named by PS2Recomp as its inspiration.
- [PCSX2](https://github.com/PCSX2/pcsx2): named by PS2Recomp as the reference for its runtime.
- Blackline Interactive: PS2Recomp's VIF1 interpreter is marked as based on their implementation.

## Code carried in this repository

| Work | Authors | Licence | Use |
|---|---|---|---|
| [SMAA](https://github.com/iryoku/smaa), including its area and search textures | Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro, Diego Gutierrez | MIT | `ps2xRuntime/third_party/smaa` |
| FidelityFX CAS | Advanced Micro Devices | MIT | ported into the sharpening shaders |
| [FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) 1.1.4 (parts) | Advanced Micro Devices | MIT | frame generation, `ps2xRuntime/third_party/fidelityfx` |
| [Shojumaru](https://github.com/google/fonts) font | Astigmatic | SIL OFL 1.1 | launcher, `launcher/assets`; lettering of the pictures in `docs/images` |

## Libraries fetched by the build

| Library | Version | Authors | Licence | Use |
|---|---|---|---|---|
| [raylib](https://github.com/raysan5/raylib) | 5.5 | Ramon Santamaria and contributors | zlib | window, input, audio output, OpenGL |
| [GLFW](https://www.glfw.org) (inside raylib) | 3.4 | Marcus Geelnard, Camilla Löwy | zlib | windowing |
| [Dear ImGui](https://github.com/ocornut/imgui) | 1.92.7 docking | Omar Cornut and contributors | MIT | launcher, debug panel |
| [rlImGui](https://github.com/raylib-extras/rlImGui) | Raylib_5_5 | Jeffery Myers | zlib | debug panel |
| [FFmpeg](https://ffmpeg.org) | n7.1 | the FFmpeg developers | LGPL 2.1 or later | movie decoding |
| [ffmpeg-msvc-prebuilt](https://github.com/System233/ffmpeg-msvc-prebuilt) | n7.1-241205 | System233 | MIT (packaging) | Windows FFmpeg DLLs |
| [ELFIO](https://github.com/serge1/ELFIO) | 3.12 | Serge Lamikhov-Center | MIT | recompiler |
| [toml11](https://github.com/ToruNiina/toml11) | 4.4.0 | Toru Niina | MIT | recompiler |
| [{fmt}](https://github.com/fmtlib/fmt) | 12.1.0 | Victor Zverovich and contributors | MIT | recompiler |
| [libdwarf](https://github.com/davea42/libdwarf-code) | 2.2.0 | David Anderson and contributors | LGPL 2.1, some files BSD 2-clause | recompiler |
| [rabbitizer](https://github.com/Decompollaborate/rabbitizer) | 1.14.3 | Decompollaborate | MIT | recompiler |
| [nlohmann/json](https://github.com/nlohmann/json) | 3.11.3 | Niels Lohmann | MIT | analyzer |
| [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) | 1.4.304.0 | The Khronos Group | Apache 2.0 / MIT | Vulkan renderer |
| [volk](https://github.com/zeux/volk) | 1.4.304.0 | Arseny Kapoulkine | MIT | Vulkan loader |
| [Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) | 3.2.1 | Advanced Micro Devices | MIT | Vulkan memory |
| [DirectX Shader Compiler](https://github.com/microsoft/DirectXShaderCompiler) | 1.8.2505.32 | Microsoft, LLVM project | NCSA, MIT and Microsoft terms | build tool for Vulkan shaders |
| [sse2neon](https://github.com/DLTcollab/sse2neon) | 1.9.1 | SSE2NEON contributors | MIT | ARM builds only |

raylib also bundles single-file libraries, each under the licence in its own header, among them miniaudio and
dr_libs (David Reid), the stb libraries (Sean Barrett and contributors), sdefl/sinfl (Micha Mettke), QOI and QOA
(Dominic Szablewski), jar_xm (Romain Dalmaso), jar_mod, glad, cgltf, par_shapes, msf_gif, m3d (bzt),
tinyobjloader-c (Syoyo Fujita and contributors) and vox_loader (Johann Nadalutti). Which of them end up in the
program depends on raylib's build options.

The Windows installer also contains [Clang and LLD](https://llvm.org) (LLVM project, Apache 2.0 with LLVM exceptions) and
[Python](https://www.python.org) (Python Software Foundation, PSF licence). It is made with
[NSIS](https://nsis.sourceforge.io) (Nullsoft and contributors, zlib/libpng).

The FFmpeg package also brings SDL2, OpenEXR, Imath, libdeflate, libjxl, Brotli, Highway, skcms, libwebp,
libvpx, libass, FriBidi, FreeType, HarfBuzz and zlib (and the NVIDIA codec headers it was built with). Their
licence texts are in `licenses/`.

## Windows interfaces used

Direct3D 11, DXGI, the D3D compiler, XInput, WinHTTP and CNG (bcrypt) from the Windows SDK, and the
WGL_NV_DX_interop OpenGL extension. No code from them is redistributed.

## Tools and references

- [PCSX2](https://github.com/PCSX2/pcsx2) (GPL v3): the reference for correct behaviour. The port was compared
  against it throughout. The 16:9 camera values are those of the PCSX2 widescreen patch for this game; the patch
  file names no author.
- [Ghidra](https://github.com/NationalSecurityAgency/ghidra), National Security Agency (Apache 2.0): analysis of
  the game executable.
- [Ghidra Emotion Engine: Reloaded](https://github.com/chaoticgd/ghidra-emotionengine-reloaded), chaoticgd
  (Apache 2.0), based on [ghidra-emotionengine](https://github.com/beardypig/ghidra-emotionengine) by beardypig.
- Gradle (to build that extension), Python, CMake, Git and Microsoft Visual Studio.

## The port

**[Claude](https://claude.com/claude-code)** (Anthropic's AI model): wrote much of the port's code, tests and documentation, directed and playtested by glhj2814. Other AI coding assistants helped too.
