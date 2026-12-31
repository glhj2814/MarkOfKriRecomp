# Playing the Mark of Kri PC port

Setup is in the [README](../README.md).

## Settings

Change settings in the launcher, or in the game under **Options > PC SETTINGS** (title screen or pause menu).
Both use `pc_settings.ini` in the folder the game runs from. Nothing is written to the game's files or memory card.

| Page | Settings (default first) |
|---|---|
| Display | Window mode (windowed, borderless, fullscreen), resolution (1280x720), aspect (16:9, 4:3, ultrawide), VSync (on), monitor, menus and HUD (wide, original shape), movies (full screen, original 4:3), FPS counter (off) |
| Graphics | Graphics preset (Automatic in a new install), upscaling (smooth, sharp pixels, high quality), render resolution (native, 2x-4x; 5x, 6x and 8x untested, only on cards with enough memory), anti-aliasing (off, SMAA, SSAA), automatic resolution (on), sharpening, texture filtering, HDR, peak brightness, paper white, HDR gamma, frame rate (60, 30, and with Vulkan 90, 120, 144, 240, unlocked), frame generation (off), ray tracing (three switches, off), renderer (OpenGL, Vulkan) |
| Audio | Master volume (100), movie volume (100), sound in the background (plays on, silent). Music and sound volumes are in the game's own Options menu |
| Controls | Keyboard keys, controller buttons, controller choice, button names (controller page), button icons (auto, Xbox, PlayStation, keyboard), deadzone, sensitivity, invert, swap sticks, trigger press point, walk tilt, background input, vibration, modern camera (off), camera speed and invert, mouse buttons and sensitivity |

Some choices are limited on integrated or small graphics cards.

**Automatic resolution** (Graphics page, on by default). With the render resolution at 3x or 4x, or SSAA 9x or 16x,
the game draws at a lower resolution while the graphics card falls behind (not below 2x), and goes back up when there
is room. What you chose is the upper limit and is not changed. Turn it off to always draw at the chosen resolution.

**Button icons.** The game's PlayStation button icons are redrawn to match what you play with. "Auto" follows the
device; you can also pick one set on the Controls page.

**Modern camera** (Controls page, off by default). The right stick or the mouse turns the camera around the
player, and L1/LB held with the right stick does the game's targeting sweep. With it off, camera and controls are the
game's own.

### FPS counter

**Display > FPS counter** (also in the launcher) shows the game's own picture rate in the top right corner.
"Details" adds the frame time, vblanks per second and game speed. Full speed is 60, or 30 if you chose the
30 fps option.

### Above 60 pictures a second

Needs the Vulkan renderer and a render resolution of 2x or more. The game itself still runs at 60; the port draws extra
pictures between two of its own. A PC that cannot keep up gets a lower resolution or fewer pictures, not a slower game.
Frame generation is a lighter way from 60 to 120, for monitors of 120 Hz or more. Ray tracing works at 30 and 60, and
together with frame generation, but not with frame rates above 60.

### Renderer: OpenGL or Vulkan

OpenGL is the default and the better tested choice. Vulkan is experimental. Choose it in the launcher
(Advanced tab) or on the Graphics page, then restart the game. If Vulkan cannot start, the game falls back to
OpenGL. The graphics synthesizer is rasterized with Direct3D 11 for OpenGL and with Vulkan compute for Vulkan.

### If a setting locks you out

- Hold **Shift** while the launcher or the game starts and it asks whether to reset all settings.
- Or run either program with `--reset-pc-settings`.

Both keep the old file as `pc_settings.ini.bak`.

## Controls

Controllers are mapped by position: A = Cross, B = Circle, X = Square, Y = Triangle, LB/RB = L1/R1,
LT/RT = L2/R2, View/Menu = Select/Start. Sticks map to sticks. Xbox-compatible pads are the tested type.

Default keys:

| Key | PS2 button |
|---|---|
| W A S D | Left stick (move) |
| Arrows | D-pad (move, menus) |
| I J K L | Right stick (turn the target beam) |
| Left Ctrl (hold) | Walk |
| F / R | L3 / R3 |
| X or Space | Cross |
| C or Esc | Circle |
| Z or Numpad 0 | Square |
| V or Numpad 1 | Triangle |
| Q / E | L1 / R1 |
| Left Shift / Right Shift | L2 / R2 |
| Enter | Start |
| Tab | Select |

All keys can be changed on the Controls page. In the PC SETTINGS pages the left mouse button
confirms and the right button goes back. Close the game with the window's close button or Alt+F4; Esc is bound
to Circle. Start skips movies.

## Saves

With the setup program, your saves are in `data\original` in the install folder. Built from the source: the memory cards are the folders `mc0` and `mc1` in `original`, next to the game executable. A card is
never formatted automatically: the game asks and you decide. Keep `original` when you clean up.

## What has been tested

| Feature | Status |
|---|---|
| Recompiled native game code | Working; not every part of the game has been played |
| GPU rasterizer (Direct3D 11 compute), 2x to 4x render resolution | Working; tested on NVIDIA only |
| 5x, 6x and 8x render resolution, never chosen automatically | **Untested option for high-end graphics cards.** Short runs in two levels on one RTX 3080: 5x and 6x held 60 fps, 8x did not always |
| Master volume, movie volume, sound in the background | New, tested with recordings of the sound at the start of the game |
| Menus and HUD in original shape | New, lightly tested |
| Installing an update from the launcher | New. Tested with copies of an install, once with the real download from GitHub. An update that has to rebuild the game is not tested yet |
| PC SETTINGS pages inside the game's Options and pause menus | Working; new, lightly tested |
| Launcher: disc check, all settings, shader preparation, update check (off by default), the look of the game's menus from your disc image | New, lightly tested |
| 16:9 widescreen (default) and original 4:3 | Working |
| Borderless and exclusive fullscreen, monitor choice, VSync | Working |
| SMAA, SSAA, sharpening, anisotropic filtering, upscaling filters | Working, lightly tested |
| HDR output | Needs Windows HDR on; tested on one monitor |
| Keyboard and controller remapping, stick settings | New, lightly tested |
| FPS counter | Working, lightly tested |
| Automatic resolution, on by default | New, lightly tested |
| Button icons in the game for Xbox pads, keyboard and PlayStation pads | New. Seen working in places, not checked on every screen |
| Modern camera (right stick or mouse turns the camera), off by default | **Experimental, lightly tested** |
| 90, 120 and 144 fps (Vulkan renderer) | Working, with small dips. 120 and 144 were played in the first levels on one fast PC (RTX 3080), about 119 and 142 on average; 90 was not measured |
| 240 fps and unlocked (Vulkan renderer), never chosen automatically | **Experimental.** Drops in busy places on the same PC |
| Frame generation, 60 to 120 with AMD FSR (Vulkan renderer), off by default | **Experimental, lightly tested** |
| Ray tracing: soft shading, shadows, water reflections (Vulkan renderer), off by default | **Experimental, lightly tested.** Needs a graphics card with ray queries |
| GPU rasterizer on Vulkan compute (used by the Vulkan renderer) | **Experimental.** Played in the first levels, on NVIDIA only |
| Add-ons: leave out the modern options you do not want | New, lightly tested |
| Crash report (`crash_reports\<date>_<time>\report.txt`) | New; has recorded a crash in testing |
| Graphics presets, with an automatic choice for your PC | New, lightly tested. Measured on one graphics card, the others are estimates |
| 60 fps (default; 30 can be chosen) | Working in the levels played; needs a fast CPU |
| Ultrawide (21:9, 32:9) | **Experimental, never tested on an ultrawide screen** |
| Vulkan renderer | **Experimental** |
| Compiled vector-unit programs (`byog.py --vu1-blocks`) | **Experimental**, not yet confirmed from a clean clone |
| Mods tab in the launcher | **Not used by the game yet.** It only lists mods and saves your on/off choices and order |

The status column reflects what was known when this was written; "working" does not mean tested across the whole game.

## Known issues

- Not play-tested from start to finish.
- AMD and Intel graphics are untested.
- The frame rate can drop in some places, among others in parts of the first level.
- Above 4x render resolution, faint dotted light lines can show between pieces of ground. Use 4x or less if they bother you.
- Performance depends heavily on the CPU. Without the compiled vector-unit programs, busy scenes are slow.
- Controller rumble is new and tried with one Xbox-type controller only. It needs exactly one Xbox-type controller and the game's own Vibration option on.
- Some button prompts may still show the PS2 icons.
- Frame rates above 60 can dip in big fights. Picture tearing and textures appearing late were seen once at 60 with ray
  tracing; the cause is not confirmed.
- The 16:9 view follows the PCSX2 widescreen patch, including its stretched 2D overlay, unless "Menus and HUD" is set to the original shape. In a window close to
  16:9 a small part of the picture edge is trimmed instead of showing black bars.
- Mods are not supported by the game yet.

When you report a problem, include your graphics card, the settings you changed and the game's log
(`last_run.log` when started from the launcher). After a crash, also attach `report.txt` from the newest folder in
`crash_reports` (in `data` in the install folder with the setup program; the launcher can open it).
Do not attach game files.
