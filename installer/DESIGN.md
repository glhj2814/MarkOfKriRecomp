# One installer that builds the game from the player's own copy

Goal: one exe on the GitHub release. The player runs it, picks their own disc image, waits, and plays. The compiled game
contains code made from the game, so no built game, generated C++ or other game file may be in the exe or on the release.

## Decision

1. **We** compile everything that is ours: runtime, shaders, launcher, recompiler. `ps2EntryRunner.exe` is built with
   `-DMOK_GAME_MODULE=ON`: it has no game code in it and loads `mok_game.dll` at start. There is one for every choice of
   renderers; the player's PC gets the chosen one, and the others stay in `kit\runner\` (README.md, "Renderers").
2. **The player's PC** makes `mok_game.dll`: executable from the disc image, `byog.py` (analyzer, recompiler, VU1
   translator), then a compiler and linker that come with the installer: `clang.exe` and `lld-link.exe` from the official
   LLVM release.
3. **NSIS** packs it, per user, without administrator rights. The player's PC downloads nothing.

The usual reason a Windows compiler cannot simply be shipped is that it needs Microsoft's headers, libraries and SDK. The
generated code does not: it uses about 20 runtime calls, SSE intrinsics (clang brings those headers) and little else.
`gamekit/include` has our own small stand-ins, and the DLL imports nothing: the exe hands it a table of functions
(`mok_game_module_abi.h`).

## The compiler: options compared

"Measured" is from this project's logs or tests; the rest is a source's figure or an estimate, as marked.

| | Installed Visual Studio / Build Tools | Microsoft's Build Tools bootstrapper | **clang + lld, only the game code (chosen)** | clang + lld, everything |
|---|---|---|---|---|
| Extra download for the player | none, if they have it | about 1.5-2.5 GB (estimate) | none; most of the 71 MB installer | as chosen, plus an SDK |
| Extra disk space | 3-5 GB for the build (measured) | about 4-7 GB (users' reports), plus the build | 276 MB installed, 0.4 GB more while building (measured) | several GB |
| Administrator rights | no | yes | no | no |
| Licence step | theirs already | player must accept Microsoft's terms | none; Apache 2.0 with LLVM exceptions | Microsoft SDK terms: may not be passed on |
| Internet while installing | for the dependencies | yes | no | yes |
| Build time, Core i9-12900K | about 80 min (measured) | the same | 3 min 13 s with 16 logical processors (measured) | longer |
| Can go wrong through | many versions and missing parts | reboots, company policies, failed downloads | virus scanners; a compiler we test less | all of these |

Building with Visual Studio stays documented in BUILDING.md for developers. The installer has one path only: a second one
would double the testing and give players different builds.

### Where the time estimate comes from

A sample of the real generated code was compiled with the settings of `mokbuild.py` (clang 22.1.3, 4 processes, low
priority): 22 of 315 game units and 3 of 24 VU1 units, all without errors.

| | |
|---|---|
| Ordinary units (131 MB of C++) | 6.0 s per MB, about 790 s in total |
| 14 units of one large function each (16 MB) | up to 44 s each, about 200 s in total |
| VU1 blocks (24 units) | 2.3 s each, 55 s in total |
| Recompiling before that | 15 s, plus up to a minute for writing the sources |
| **All, one after the other** | **about 17-18 minutes of CPU time** |

Measured since then, complete build from the disc image with 23 compilers on 16 logical processors: 193 s, all processes
together at most 5.6 GB of memory. Estimates for others: 5-10 minutes on a 6-8 core PC, 15-25 on an old 4-core one. Today's Visual Studio build is slow for another reason as well: its 7242 files compile one by one (no `/MP`,
no unity build), and each reads the full runtime headers.

One process needs up to 650 MB of memory for the largest functions and about 200 MB otherwise (measured). `mokbuild.py`
starts one process per 700 MB of free memory, and leaves one core free.

### Sizes

| | Size |
|---|---|
| Installer exe | 71 MB (measured) |
| Installed: clang + lld | 195 MB (measured) |
| Installed: FFmpeg DLLs | 33 MB: the 15 of 28 that are needed (measured) |
| Installed: rest (exe, launcher, recompiler, Python) | 48 MB (measured) |
| Work folder while building | 395 MB at most (measured) |
| `mok_game.dll` | 81 MB (measured) |

The installer asks for 1.2 GB on top of its own size, which leaves room.

## Packing: NSIS

| | NSIS 3.10 | Inno Setup 7 | Our own exe |
|---|---|---|---|
| Licence | zlib/libpng | Inno Setup licence, free | ours |
| Compression, uninstaller, silent mode, Unicode | yes | yes | to be written |
| Already on the build PC | yes | no | - |

Both are fine; NSIS is already there. It copies files and removes them again. Everything the player sees is a
window of ours (`MokSetup.exe`), and the Start menu's "Build or repair the game" opens the same window later.

## The window

`MokSetup.exe` looks and works like the launcher because it is made of the launcher's own files (`launcher_window`, `launcher_ui`,
`launcher_look`; a target in `launcher/CMakeLists.txt`), not of copies. The setup exe unpacks it to a temporary folder and starts it; it asks
everything, then starts the same setup exe with `/S` and the answers. So there is one way to install, the one the tests use.

- **Disc image first**, so that all later pages have the game's own art and sounds, read from the image into memory. Before that, or
  when it is chosen later, they have the launcher's plain blue look. Nothing of the art is in the setup exe or written to the disk.
- **It always answers.** Its thread only draws. Copying, building and removing are programs of their own; the image, the folder and
  the PC are looked at on other threads. While a step says nothing, the time goes on and the bar has a light running over it. A
  build that ends without a word is reported with its code and its log, and "Try again" goes on from the finished pieces.
- **Without Direct3D 11** it ends with code 77, and the setup and the uninstaller show NSIS' own pages instead; "Build or repair the game"
  then has the plain window of `setup/setup_main.cpp`. So these stay, and must offer the same choices.

## Steps on the player's PC

1. The installer checks Windows, folder and space, then copies its files to `%LOCALAPPDATA%\Programs\MarkOfKri` (or a
   folder of the player's choice).
2. `MokSetup.exe`, which asked for the copy before step 1, starts `mokbuild.py`, which
   1. checks its own files against `payload.json` (SHA-256), the free space, and that the game is not running;
   2. checks the copy: executable by SHA-256, then the whole image by SHA-256 (another dump gives a warning only);
   3. recompiles, applies the port's fix, translates the VU1 programs;
   4. compiles about 340 units, several at a time, at low priority;
   5. links and loads the DLL once as a test;
   6. puts `mok_game.dll` in place in one step, writes `launcher.ini` if there is none, and deletes the work folder.
3. "Play" opens the launcher.

**ISO or ELF.** Both work for building. An ELF alone cannot be played, because the game reads levels, sound and movies from
the disc image all the time; the window says so and the launcher asks for the image. Other formats (.chd, .cso, .bin, .7z,
.zip, .rar), other regions, and patched or cut-off images each get their own message.

**Stopping and errors.** Each object file gets its final name only when complete, so a new start compiles only what is
missing. The key of a build is made of the ELF's hash, the kit's hash and the options; if one differs, it starts afresh.
Every failure gives a plain sentence, a hint and a log file. Closing the window ends all compilers (Windows job object).

**Saves.** They are beside the ELF: `data\original\mc0`, `mc1` and the markers `mc0.formatted`, `mc1.formatted`. A card
without its marker looks unformatted, and the game offers to format it. So no step of install, build or repair touches
anything named `mc*`, the uninstaller keeps all of it by default or deletes all of it after a second question, and
nothing here ever creates a marker.

**Privacy.** No network access, no telemetry.

## Exe and DLL from two compilers

- Only plain types cross the border; both sides use the x64 Windows calling convention. Before anything runs, the DLL
  compares ABI version, struct sizes and offsets with its own and refuses on any difference.
- The runtime throws C++ exceptions through game functions. Game code has no destructors or handlers, so unwind tables
  (`-funwind-tables`) are enough. `tests/test_module.py` tests this with an exe made by Visual Studio.
- Threads get the exe's 64 MB stack (`/STACK`), as in the normal build; `__chkstk` is ours.
- The headers for the game code are cut out of the runtime's own headers at packaging time (`make_kit.py`), so they cannot
  go out of date unnoticed.

## Risks

1. **Float results.** The tested build uses MSVC. The kit turns off fused operations, reordering and strict aliasing, and
   the VU1 code respects the rounding mode, so results should match, but this has to be shown: compare the VU1 oracle,
   physics (the training wall) and a demo recording with the normal build.
2. **Speed.** Calls from the game code to the runtime go through a pointer, and the linker cannot merge the two. The
   VU1 replays run at the same speed as in the normal build (10-18 ns per cycle in both); the EE code was not timed in the game.
3. **Virus scanners.** An unsigned installer with a compiler inside can cause a false alarm; SmartScreen will warn. Only a
   code-signing certificate really helps.
4. **Call trace.** `PS2X_TRACE_CALLS` does not work with this DLL, and crash logs show addresses instead of function names.

## Licences of what is passed on

The port is GPL 3.0, so every release of the exe needs the exact source it was built from: tag that commit, and attach the
installer to the release of that tag.

LLVM (Apache 2.0 with LLVM exceptions), Python (PSF), FFmpeg DLLs (LGPL 2.1: separate DLLs that the player can replace; keep
the licence texts and the link to the source), Microsoft's C++ runtime DLLs (redistributable), NSIS (zlib/libpng), and
everything in THIRD_PARTY_NOTICES.md. Passing on a compiled program also needs the notices of the libraries inside raylib
(miniaudio, stb, dr_libs), which the source-only release did not.
