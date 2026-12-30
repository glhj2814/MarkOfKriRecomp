# Building the Mark of Kri PC port (Windows)

The repository contains no game code. You make that part once, on your own computer, from your own disc
image (step 3); then you build the port like any CMake project.

## 1. Prerequisites

- Visual Studio 2022 or newer with "Desktop development with C++" (MSVC v143, Windows 10/11 SDK)
- CMake 3.21 or newer (the one bundled with Visual Studio works)
- Python 3.8 or newer (standard library only)
- Git, and internet access for the first build
- Your own disc image of The Mark of Kri, USA version (SCUS-97140), as a plain `.iso`. Keep it outside the
  repository. Nothing else is needed: the executable is taken from the image.

CMake downloads these automatically:

| Dependency | Version | Source |
|---|---|---|
| raylib | 5.5 | https://github.com/raysan5/raylib |
| Dear ImGui (launcher and debug UI) | v1.92.7-docking | https://github.com/ocornut/imgui |
| rlImGui (debug UI only) | Raylib_5_5 | https://github.com/raylib-extras/rlImGui |
| ELFIO, toml11, {fmt}, libdwarf, rabbitizer, nlohmann/json (recompiler tools) | see [CREDITS.md](CREDITS.md) | GitHub |
| Vulkan-Headers, volk, Vulkan Memory Allocator (Vulkan renderer) | see [CREDITS.md](CREDITS.md) | GitHub |
| DirectX Shader Compiler (only if no SPIR-V capable `dxc` is found; about 48 MB) | 1.8.2505.32 | nuget.org |
| FFmpeg (LGPL, shared, prebuilt MSVC) | n7.1-241205 | https://github.com/System233/ffmpeg-msvc-prebuilt |

## 2. Get the source

```
git clone https://github.com/glhj2814/MarkOfKriRecomp.git
cd MarkOfKriRecomp
```

## 3. Generate the game code from your own disc (one time)

```
python tools/byog/byog.py "C:\games\Mark of Kri, The (USA).iso"
```

It asks which graphics API to build: OpenGL and Vulkan together (you switch between them in the launcher), or OpenGL only.
`--renderer all` or `--renderer opengl` answers in advance. Use the `cmake` command it prints at the end.

The script

1. takes `SCUS_971.40` out of the image and checks its SHA-256
   (`10eb2236a43dc07daf32cb2e9372c902811019fa898a9b3d2f59bd4b577fcb58`). Any other version is refused, because
   the port's fixes use addresses in this one. It also hashes the whole image and warns if it is not the
   one the port is tested with;
2. builds this repository's analyzer and recompiler in `build/byog_tools`;
3. runs them on the executable, applies the port's one code fix and writes about 7200 C++ files and
   `sources.cmake` to `generated/mark_of_kri`. This part takes under a minute.

The executable goes to `original/SCUS_971.40`. The script also writes `launcher.ini` (where the build and your disc
image are) unless you already have one.

The disc image is only read. `original/`, `generated/`, `build/` and `launcher.ini` are in `.gitignore`: what is in
them comes from the game or names your own folders, so never commit, upload or share it. Run the script again after an update that changes `ps2xRecomp`,
`ps2xAnalyzer` or `tools/byog`.

Useful options: `--skip-image-hash` (faster), `--cmake <path>`, `--generator "Visual Studio 17 2022"`,
`--vu1-blocks` (see step 5), `--tools-dir <folder>` (use an already built `ps2_analyzer` and `ps2_recomp`), `--keep-work` (keep the
recompiler's configuration and logs in `generated/work`).

## 4. Configure and build the runner

```
cmake -S . -B out/build -A x64
cmake --build out/build --config Release --target ps2EntryRunner
```

Use the first command exactly as `byog.py` printed it: with "OpenGL only" it ends in `-DMOK_ENABLE_VULKAN=OFF`.
If you gave `byog.py` a `--generator`, add the same one here as `-G "..."`. Keep the build folder `out/build`:
the `launcher.ini` that `byog.py` wrote points there.

Useful options: `-DPS2X_ENABLE_FFMPEG=OFF` (no movies), `-DPS2X_ENABLE_SCCACHE=OFF`.
Leave `PS2X_ENABLE_DEBUG_UI` on: the build does not support turning it off at the moment.
The first build compiles about 7200 generated files and can take hours; later builds only compile changes.
The FFmpeg DLLs are copied next to `ps2EntryRunner.exe` after the build.

## 5. Run

```
out\build\ps2xRuntime\Release\ps2EntryRunner.exe original\SCUS_971.40 "C:\games\Mark of Kri, The (USA).iso"
```

Run it from the repository folder. Settings (`pc_settings.ini`) are created in the folder you start it from. The shader
caches (`gs_gpu_raster_*.cso` and `vk_pipeline_cache.bin`) are written beside `ps2EntryRunner.exe`; they can be deleted
and are made again at the next start. Memory cards are the folders `mc0` and `mc1` next to `SCUS_971.40`, so your saves are in `original`: keep that
folder when you clean up. Running `byog.py` again does not touch them.

### Launcher (optional)

```
cmake -S launcher -B launcher/build -A x64
cmake --build launcher/build --config Release --target MarkOfKriLauncher
launcher\build\Release\MarkOfKriLauncher.exe
```

You can also double-click it. It reads the `launcher.ini` that `byog.py` wrote in the repository folder, so the game, the
executable in `original` and your disc image are already set. It looks for `launcher.ini` beside its own `.exe` first, then
in the folders above it; `--root <folder>` names the folder instead.

### Optional: compiled VU1 blocks (faster, experimental)

The PS2's VU1 programs run on an interpreter by default, and busy scenes are slow that way. `byog.py` can translate them too:

1. Run step 3 again with `--vu1-blocks` added. The programs are inside the executable, so nothing has to be recorded.
2. Run the `cmake -S . -B out/build ...` command from step 4 again, so that CMake finds the new files (it prints
   `Generated VU1 blocks`), and build.

The files go to `generated/mark_of_kri/vu1`. They contain game code: do not commit or share them.
See `ps2xRuntime/docs/vu1-block-recompiler.md`.

## 6. Tests (optional)

`cmake --build out/build --config Release --target ps2x_tests` then run `ps2x_tests.exe`. To build the tests
without a disc image, configure with `-DMARK_OF_KRI_FULL_GENERATED_TABLE=OFF`; `ps2EntryRunner` then has no game in it.
`MOK_VU_REPLAY=<capture>` additionally replays captured game VU1 programs (needs your own capture).

## Troubleshooting

- "The Mark of Kri game code has not been generated yet": do step 3, then configure again.
- "SCUS_971.40 is not on this disc" or a SHA-256 mismatch: the image is another region or version, is patched,
  or is damaged. Only the unmodified USA version works.
- "this is not a plain 2048-byte-per-sector .iso image": unpack archives and convert `.cso`, `.chd` or `.bin` first.
- "ps2_analyzer failed" or "ps2_recomp failed": the message names the log file in `generated/work`.
- Shader compile errors at first start: update the GPU driver; the rasterizer needs D3D11 FL 11.0 with FP64.
- Black screen with sound: make sure the ISO path is the second argument.
