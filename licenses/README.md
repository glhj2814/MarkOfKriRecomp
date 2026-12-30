# Third-party licence texts

Copied unchanged from the versions this project downloads or includes. [CREDITS.md](../CREDITS.md) says where each
work is used.

| File | Work |
|---|---|
| `raylib.txt`, `glfw.txt` | raylib 5.5 and the GLFW copy inside it |
| `dear-imgui.txt`, `rlImGui.txt` | debug panel, launcher |
| `Vulkan-Headers.txt`, `Vulkan-Headers-MIT.txt`, `Apache-2.0.txt`, `volk.txt`, `VulkanMemoryAllocator.txt` | Vulkan renderer |
| `DirectXShaderCompiler-*.txt` | shader compiler used while building |
| `SMAA.txt` | `ps2xRuntime/third_party/smaa` |
| `FidelityFX-SDK.txt` | frame generation (`ps2xRuntime/third_party/fidelityfx`) |
| `FidelityFX-CAS.txt` | sharpening shader (`mok_pc_settings.cpp`, `shaders/present/cas_ps.hlsl`) |
| `ELFIO.txt`, `toml11.txt`, `fmt.txt`, `rabbitizer.txt`, `nlohmann-json.txt` | recompiler and analyzer |
| `libdwarf.txt`, `libdwarf-LIBDWARFCOPYRIGHT.txt`, `LGPL-2.1.txt` | recompiler; the LGPL 2.1 text also applies to FFmpeg |
| `FFmpeg-LICENSE.md`, `FFmpeg-CREDITS.txt`, `ffmpeg-msvc-prebuilt.txt` | FFmpeg n7.1 and its Windows package |
| `ffmpeg-dll-*.txt` | the other libraries in that package. FreeType is used under the FreeType License (`-FTL`) |
| `sse2neon.txt` | ARM builds only |

## Sources of the texts fetched from upstream (2026-12-21)

The FFmpeg package lists its sources as Git submodules; the commits below are the ones of its tag `n7.1-241205`.

| File | Source |
|---|---|
| `FFmpeg-CREDITS.txt` | https://raw.githubusercontent.com/FFmpeg/FFmpeg/b08d7969c550a804a59511c7b83f2dd8cc0499b8/CREDITS |
| `FFmpeg-LICENSE.md` | https://raw.githubusercontent.com/FFmpeg/FFmpeg/b08d7969c550a804a59511c7b83f2dd8cc0499b8/LICENSE.md |
| `FidelityFX-CAS.txt` | https://raw.githubusercontent.com/GPUOpen-Effects/FidelityFX-CAS/master/LICENSE.txt |
| `ffmpeg-dll-Imath.txt` | https://raw.githubusercontent.com/AcademySoftwareFoundation/Imath/v3.1.12/LICENSE.md |
| `ffmpeg-dll-OpenEXR.txt` | https://raw.githubusercontent.com/AcademySoftwareFoundation/openexr/55d1a1404cec5b4b187009d9f7fe55a5622ac4e5/LICENSE.md |
| `ffmpeg-dll-SDL2.txt` | https://raw.githubusercontent.com/libsdl-org/SDL/c98c4fbff6d8f3016a3ce6685bf8f43433c3efcc/LICENSE.txt |
| `ffmpeg-dll-brotli.txt` | https://raw.githubusercontent.com/google/brotli/36533a866ed1ca4b75cf049f4521e4ec5fe24727/LICENSE |
| `ffmpeg-dll-freetype-FTL.txt` | https://gitlab.freedesktop.org/freetype/freetype/-/raw/42608f77f20749dd6ddc9e0536788eaad70ea4b5/docs/FTL.TXT |
| `ffmpeg-dll-freetype.txt` | https://gitlab.freedesktop.org/freetype/freetype/-/raw/42608f77f20749dd6ddc9e0536788eaad70ea4b5/LICENSE.TXT |
| `ffmpeg-dll-fribidi.txt` | https://raw.githubusercontent.com/fribidi/fribidi/68162babff4f39c4e2dc164a5e825af93bda9983/COPYING |
| `ffmpeg-dll-harfbuzz.txt` | https://raw.githubusercontent.com/harfbuzz/harfbuzz/9ef44a2d67ac870c1f7f671f6dc98d08a2579865/COPYING |
| `ffmpeg-dll-highway.txt` | https://raw.githubusercontent.com/google/highway/457c891775a7397bdb0376bb1031e6e027af1c48/LICENSE-BSD3 |
| `ffmpeg-dll-libass.txt` | https://raw.githubusercontent.com/libass/libass/e46aedea0a0d17da4c4ef49d84b94a7994664ab5/COPYING |
| `ffmpeg-dll-libdeflate.txt` | https://raw.githubusercontent.com/ebiggers/libdeflate/v1.18/COPYING |
| `ffmpeg-dll-libjxl-PATENTS.txt` | https://raw.githubusercontent.com/libjxl/libjxl/538c140df1e5390ce51b90a81058c53ca5af5aad/PATENTS |
| `ffmpeg-dll-libjxl.txt` | https://raw.githubusercontent.com/libjxl/libjxl/538c140df1e5390ce51b90a81058c53ca5af5aad/LICENSE |
| `ffmpeg-dll-libvpx-PATENTS.txt` | https://raw.githubusercontent.com/webmproject/libvpx/6f0c446c7b88d384a1c09caf33ec132e7ee24aea/PATENTS |
| `ffmpeg-dll-libvpx.txt` | https://raw.githubusercontent.com/webmproject/libvpx/6f0c446c7b88d384a1c09caf33ec132e7ee24aea/LICENSE |
| `ffmpeg-dll-libwebp-PATENTS.txt` | https://raw.githubusercontent.com/webmproject/libwebp/4c85d860ea4ebddd47e4718880036268a80c1492/PATENTS |
| `ffmpeg-dll-libwebp.txt` | https://raw.githubusercontent.com/webmproject/libwebp/4c85d860ea4ebddd47e4718880036268a80c1492/COPYING |
| `ffmpeg-dll-nv-codec-headers.txt` | https://raw.githubusercontent.com/FFmpeg/nv-codec-headers/c69278340ab1d5559c7d7bf0edf615dc33ddbba7/include/ffnvcodec/nvEncodeAPI.h (the notice at the top of the file) |
| `ffmpeg-dll-skcms.txt` | https://skia.googlesource.com/skcms/+/42030a771244ba67f86b1c1c76a6493f873c5f91/LICENSE?format=TEXT (decoded from base64) |
| `ffmpeg-dll-zlib.txt` | https://raw.githubusercontent.com/madler/zlib/v1.3.1/LICENSE |
| `ffmpeg-msvc-prebuilt.txt` | https://raw.githubusercontent.com/System233/ffmpeg-msvc-prebuilt/n7.1-241205/LICENSE |
| `sse2neon.txt` | https://raw.githubusercontent.com/DLTcollab/sse2neon/v1.9.1/LICENSE |
