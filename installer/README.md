# The installer

One Windows program, `MarkOfKri_Setup_<version>.exe`, for people who own the game. It installs the port, asks for the
player's own copy, builds the game from it on their PC, and starts the launcher. It contains nothing of the game,
downloads nothing and needs no administrator rights. Why it works this way: [DESIGN.md](DESIGN.md).

## What the player needs

- 64-bit Windows 10 version 1903 or later, 4 GB of free memory while building, and the disk space the installer states.
- Their own disc image of The Mark of Kri, USA version (SCUS-97140), as a plain `.iso`.
  `SCUS_971.40` alone is enough to **build**, but not to **play**: levels, sound and movies are read from the disc image
  during the game. The launcher asks for the image then.

## Where things are

| Folder below the install folder | Contents | Update or repair | Uninstall |
|---|---|---|---|
| `app\` | launcher, `MokPcCheck.exe`, `ps2EntryRunner.exe` with the chosen renderers, DLLs | replaced | removed |
| `app\mok_game.dll`, `mok_game.json` | the game code, built here | rebuilt if it no longer fits | removed |
| `app\launcher.ini`, `data\pc_settings.ini`, `data\mods\` | settings and mods | kept | kept, unless ticked |
| `data\original\mc0`, `mc1`, `mc0.formatted`, ... | **saves**: card folders and their markers | never touched | kept, unless ticked |
| `data\crash_log.txt`, `data\crash*\` | crash reports | never touched | kept, unless ticked |
| `data\original\SCUS_971.40` | the game's program, taken from the player's copy | kept | removed |
| `data\original\look\MarkOfKri_emblem.ico` | desktop icon with the emblem of the main menu, drawn from the player's copy | kept | removed |
| `kit\` | compiler and the port's sources; `kit\runner\`: `ps2EntryRunner.exe` for every choice of renderers | replaced | removed |
| `setup.ini` | the desktop shortcut: wanted, made or not; the renderers | kept | removed |
| `work\` | unfinished build; deleted after a good build | kept | removed |
| `logs\` | the last ten build logs | kept | removed |

Crash reports are recognised by name: whatever lies directly in `data\` and begins with `crash`. The crash logger
writes to `data\crash_reports\`. If it cannot, it uses `%LOCALAPPDATA%\MarkOfKri\crash_reports\`; other installs share that one, so
the uninstaller leaves it alone.

A memory card without its `.formatted` marker looks unformatted to the game, so the two are kept or deleted together.
Nothing here ever makes a marker: formatting a card is the player's choice in the game.

### Desktop shortcut

The setup window has a check box, "Make a desktop shortcut once the game is built"; for a silent install the switch is
`/DESKTOPSHORTCUT`. The choice is stored in `setup.ini`, and `mokbuild.py` makes the shortcut after a **successful** build, also
when that is a later one from "Build or repair the game". A failed or stopped build makes none. It is made once: updates and
repairs do not make a second one or bring back one that was deleted, unless the box is ticked again. The uninstaller removes
it if it still leads to this install.

It opens the launcher, not `ps2EntryRunner.exe`: that program needs the paths of `SCUS_971.40` and of the disc image on its
command line, shows a console window, and does not prepare the shaders first. Its icon is made from the logo on the player's disc image
(`MarkOfKriLauncher.exe --make-icon`); without an image, and everywhere else, the icon is `launcher/assets/MarkOfKri.ico`, our own drawing; the setup, the uninstaller, the Start menu and the entry in Windows' list of
apps use the same file. `build_installer.py` always takes it from there and draws the installer's
side picture around it (`art/make_art.py`, needs Pillow). Only `MokSetup.exe` has to be built again after a change of the
icon; `build_installer.py` stops and says so if it was not.

### Renderers

A page of the setup lets the player choose what draws the game. `app\ps2EntryRunner.exe` contains only the renderers ticked there:
Vulkan, Direct3D 11, both, or none (then the processor draws, at the PS2's own resolution; every build can do that).

- **Recommendation.** `MokPcCheck.exe` asks Windows and the graphics drivers what this PC can run, and the page ticks what it
  recommends: Vulkan where it runs, else Direct3D 11, else the processor. What cannot run is grey, with the reason. It only reads,
  and nothing is sent. If the check fails or takes over a minute, the page says so, nothing is grey and Direct3D 11 is ticked.
  Vulkan has been tested on one graphics card only, a GeForce RTX 3080; the page says that too.
- **How.** We build the program once for every choice (`MOK_RENDERERS`), and all of them are in `kit\runner\`. `mokbuild.py renderer`
  copies the chosen one to `app\`. So a change takes seconds, needs no internet, and the game is not built again: `mok_game.dll` is
  the same for all of them.
- **Changing it later:** "Change renderers..." on the launcher's Advanced tab, or the setup again. An update keeps the choice.
  An install from before the choice gets what is recommended, and keeps the renderer its settings name.
- With two renderers in the game, `renderer=` in `data\pc_settings.ini` says which one draws. If it names one that is not there, the
  other one is used, and the line stays.
- Add-ons that need Vulkan are grey without it, and keep their ticks.
- The only list is `ps2xRuntime/include/runtime/mok_renderers.h`. `build_installer.py` asks the packed launcher for it
  (`--list-renderers`), writes `renderers.nsh` for the page, and stops when `RENDERERS` in `mokbuild.py` differs.

### Add-ons

Two pages of the setup offer the modern PC options as add-ons, with a check box each. Ticked: the option is in the launcher and
in the game's PC SETTINGS, and starts with a sensible value. Not ticked: it is off and hidden in both. With nothing ticked the
game looks and plays like the original (4:3, the PS2's resolution, 60 pictures a second). Fixes of the port are always there.

- The only list is `ps2xRuntime/include/runtime/mok_addons.h`. The game and the launcher include it; `build_installer.py` asks the
  packed launcher for it (`--list-addons`) and writes `addons.nsh` for the pages.
- The choice is in `data\pc_settings.ini` (`addon.<id>=1` or `0`). No line means ticked, so older files work as before. The
  player's values of an add-on that is not ticked stay in the file.
- Changing it later: the **Add-ons** tab of the launcher (also "Modify" in the list of installed apps), or the setup again. An
  update without a new choice keeps it.
- A new add-on: one line in `kAddons`, its settings in `kSettings`. The two pages have room for six each.

### Silent use

```bat
MarkOfKri_Setup_<version>.exe /S [/DESKTOPSHORTCUT] [/RENDERERS=<list>] [/ADDONS=<list>] [/D=C:\a folder]     (/D= comes last, without quotes)
kit\python\python.exe -I -B kit\mokbuild.py build --source "D:\my disc.iso" [--shortcut yes]
kit\python\python.exe -I -B kit\mokbuild.py renderer --set vulkan,d3d11
uninstall.exe /S [/DELETESAVES] [/DELETESETTINGS] [/DELETEREPORTS]
```

`/RENDERERS=` takes `vulkan`, `d3d11`, both with a comma, `cpu`, or `auto` (what the check of this PC recommends). Without it an
update keeps the choice, and a new install does the same as with `auto`.

`/ADDONS=` takes `all`, `none`, `preset` (what is ticked in a new install) or ids with commas. Without it a new install gets `preset`.

Exit codes of the setup: 0 done, 1 cancelled, 3 the folder has other files, 4 not enough disk space, 7 the game is running, 9 installed, but the add-ons were not saved,
8 cannot write, 10 installed as with `/RENDERERS=auto`, because the list had an unknown name. Those of `mokbuild.py` are at its top.

## Making the installer

This script downloads nothing. Get the inputs first; `downloads.json` has the addresses, sizes and SHA-256 values.

1. Get LLVM and Python as listed in `downloads.json`, and NSIS 3.10 or later (<https://nsis.sourceforge.io>).
2. Use a **clean copy** of the port, with no code made from the game in it. In the clean copy:

   ```bat
   for %r in (cpu d3d11 vulkan vulkan+d3d11) do (
     cmake -S . -B build -G "Visual Studio 18 2026" -A x64 -DMOK_GAME_MODULE=ON -DMOK_RENDERERS=%r -DCMAKE_EXE_LINKER_FLAGS="/machine:x64 /PDBALTPATH:%_PDB%"
     cmake --build build --config Release --target ps2EntryRunner ps2_analyzer ps2_recomp
     xcopy /i /y build\ps2xRuntime\Release\*.dll build\runners\%r
     xcopy /i /y build\ps2xRuntime\Release\ps2EntryRunner.* build\runners\%r
   )
   cmake -S launcher -B build\launcher -G "Visual Studio 18 2026" -A x64
   cmake --build build\launcher --config Release --target MarkOfKriLauncher
   installer\setup\build_setup.cmd build\setup
   ```

   `runner_dir` in `paths.json` is `build\runners`. One build folder does for all four: only what depends on the renderers is compiled
   again. (In a `.cmd` file write `%%r` and `%%_PDB%%`.)

   The tested builds are made with Visual Studio 2026 (v145); `crt_dir` must be the runtime of the same version. Set
   `CL=/d1trimfile:<folder above the clean copy>\` first, or the programs contain your folder names and the scan stops.

   Do not use Ninja with `CMAKE_BUILD_TYPE=Release`: that turns on fast-math and AVX2, which changes the game's maths.
3. Copy `installer\paths.example.json` to `installer\paths.json` and fill in the paths (relative to that file).
4. Check, look at the payload, then make the exe:

   ```bat
   python installer\build_installer.py --config installer\paths.json --check
   python installer\build_installer.py --config installer\paths.json --version 0.1.0-alpha --stage-only
   python installer\build_installer.py --config installer\paths.json --version 0.1.0-alpha
   ```

The payload is made from fixed lists and then scanned; the run stops if a file looks like the game or code made from it.

## Tests

```bat
python installer\tests\test_engine.py
python installer\tests\test_install.py --setup <setup exe> --iso <your image> --elf <SCUS_971.40> --work <new folder> --jobs 4
python installer\tests\compare_with_game.py installer\dist\payload <SCUS_971.40> <your image>
python installer\tests\test_module.py --repo . --llvm <LLVM folder> --vcvars <vcvars64.bat> --work <new folder>
```

The first needs only Python: invented disc images, wrong files, dry run, disk space, resume, saves, shortcut, renderers. The second
installs, builds, updates, stops, resumes and removes for real, with a stand-in for the desktop; the third looks for pieces of
the game in the payload (it needs numpy). The last compiles invented functions with the installer's compiler and calls them
from a Visual Studio program.

Tests set `MOK_TEST_DESKTOP` to their stand-in for the desktop. While it is set, the setup and the uninstaller never show a window:
without `/S` they end at once with code 2, unless `MOK_TEST_WINDOW` is set too, for tests on a desktop of their own. The Start menu
entries go beside the stand-in and the uninstall key is `MarkOfKriPortTest`. `MOK_TEST_PC_CHECK` is a file `MokPcCheck.exe` gives out instead of
checking, or `fail`. Start them from Python, PowerShell or cmd: Git Bash turns `/S` into a path.

`MokSetup.exe` shows the pages of the setup, the build and the uninstaller in the launcher's look. `tests/test_setup_look.py` uses it as a
player would: keyboard, controller and mouse from the setup exe to the finished install, with a stand-in for the long build, also one
that says nothing for a minute and one that is killed. Its windows are hidden and on a desktop of their own.

```bat
python installer\tests\test_setup_look.py --setup <MarkOfKri_Setup_x.exe> --iso <your image> --elf <SCUS_971.40> --work <new folder>
```

For it, `MOK_TEST_SETUP` adds arguments to the window the setup opens (`setup/setup_look.h`), `MOK_TEST_ENGINE` names the stand-in for
`mokbuild.py`, and `MOK_TEST_NO_D3D11` makes the window say that it cannot be shown. The pictures it makes with your image hold game art: keep them.

To try the build without the window, in an installed folder:

```bat
kit\python\python.exe -I -B kit\mokbuild.py build --source "D:\my disc.iso" --dry-run
```

## Before publishing one

- Try it on a PC (or Windows Sandbox) without Visual Studio, with a user name that has a space and an accent.
- Install, build, play, save; install the same version again; uninstall; install again: the save must still be there.
- Compare the game with the normal build: a different compiler made the code (DESIGN.md, "Risks").
- The exe is not signed, so Windows SmartScreen warns on the first start. Publish its SHA-256 next to it.
