# Changelog

## 0.1.3-alpha (2026-12-31)

- New Audio page in PC SETTINGS and in the launcher: master volume, movie volume, and silence while another window is in front.
- New setting "Menus and HUD" (Display page): in widescreen, text, prompts and marks can keep their original shape. The
  parchment scroll and the title logo stay wide.
- Render resolution 5x, 6x and 8x, marked as untested, for high-end graphics cards with 8 GB or more. No preset picks them, and
  automatic resolution steps down from them. Known issue: above 4x faint dotted light lines can show between pieces of ground.
- At high frame rates the automatic resolution changes far less often between 4x and 3x.
- The launcher can install an update: it downloads the setup from this project's releases, checks its SHA-256, keeps a copy of the
  installed version and puts it back if the update does not finish. Saves and settings stay.
- After a crash, "Report on GitHub" shows the text of a report and opens GitHub with it filled in. Nothing is sent by itself.
- The playing guide names the right crash file: `report.txt` in the newest folder in `crash_reports`.

## 0.1.2-alpha (2026-12-31)

- Fixed four levels that stopped after their loading pictures: the second and third village levels, the second island level and
  the island exam. The game now waits for the loading pictures to end before it reads the picture that opens the level.
- Fixed Rau falling through the boat at the start of the second island level. The game's test for moving objects under his feet
  read a flag of the vector unit that was never updated.
- The 989 Studios logo video from the disc now plays when the game starts. The original has it on the disc but never shows it.
  Start skips it.
- The FRAME RATE text in PC SETTINGS said that 30 is the original's rate; the original plays at 60.
- Building the game: a rare false error at the end when everything goes into one file, resuming inside blocks that belong to a
  larger function, and a reciprocal square root of the vector unit (not used by this game).

## 0.1.1-alpha (2026-12-30)

### Launcher
- The launcher looks like the game's own menus: mist, lettering, scroll, sword pointer and menu sounds. All of it is read from your
  own disc image while the launcher runs; nothing of it is in the download. Without a disc image it keeps its plain look.
- Graphics presets in the launcher and in PC SETTINGS: Automatic, Low, Medium, High, Ultra, and Custom for your own mix. Automatic
  looks at your graphics card, processor and monitor, says why it chose what it did, and never picks 240. It goes above 60
  only with Vulkan and the add-on "More than 60 pictures a second", which a usual install leaves out. A new install starts with
  Automatic; settings you already have stay as they are.

### Above 60 pictures a second (Vulkan)
- A new method makes the extra pictures: the graphics card works out where things are in between, which takes far less processor time.
- 240 has fewer big drops than before: it gives way later, and render resolution gives way before the frame rate. It still does not
  hold everywhere and stays experimental.
- Fixed a picture that could be shown after a later one, seen as flickering of the whole screen. Extra pictures are now also at
  most one resolution step below the real ones, so that sharpness no longer changes from picture to picture.
- Calmer rate changes: a rate that did not hold is tried again after longer and longer waits instead of going up and down.
- A picture that takes a few milliseconds too long costs one late picture, no longer a whole step of the game.
- The Vulkan rasterizer also runs on graphics cards that offer only one graphics queue. Tried on an NVIDIA card made to act like
  one, not on such a card itself.
- Frame generation: sharper pictures in motion, and things no longer appear twice where there is thin haze.

### Other fixes
- Closing the window while the game is still starting now ends it properly.
- Button names in texts: "Press Start" is shown with your controller's name for that button too.
- Clearer texts in PC SETTINGS: why a frame rate stays at 60, what frame generation does, and which renderer is installed.

## 0.1.0-alpha (never released)

First public alpha of the Windows port of The Mark of Kri (USA, SCUS-97140). Changes are relative to upstream
PS2Recomp. You build it from your own disc image; no game content is distributed.

### Game running
- Build script that checks your disc image and generates the game code locally.
- Game movies play through the game's own player; Start skips every movie.
- Fixed an invisible wall in the training area (vector unit branch handling).
- Fixed several boot and movie problems: black movies, a hang at the end of a video stream, a script formatting
  error that sent the game to the wrong level.
- Fixed a start that took over 30 seconds when a USB device does not answer (only checked with an Xbox controller).
- Smoother audio when the game runs below full speed.
- Memory cards are never formatted without your choice.

### Graphics
- Multithreaded graphics synthesizer on its own thread, plus a Direct3D 11 compute rasterizer.
- Render resolution up to 4x, anisotropic filtering, SMAA, SSAA, sharpening, upscaling filters, HDR.
- 16:9 widescreen matching the PCSX2 patch; ultrawide (experimental, untested).
- Loading screen and cutscene black bars reach the screen edge.
- Vulkan renderer next to OpenGL, with its own compute rasterizer (experimental).
- Ray tracing: soft shading, shadows and water reflections, each with its own switch (Vulkan, experimental).

### Performance
- Vector unit 1 block recompiler (experimental when building from your own disc).
- 60 fps, on by default; 30 can be chosen.
- Automatic resolution, with an on/off setting: heavy resolutions step down while the graphics card falls behind.
- Vector unit 1 and graphics set-up on threads of their own.
- High frame rates, 90 to 240 and unlocked (Vulkan, experimental, off by default).
- Frame generation from 60 to 120 with AMD FSR (Vulkan, experimental, off by default).

### PC features
- PC SETTINGS pages (Display, Graphics, Controls) inside the game's Options and pause menus.
- Keyboard and controller remapping, stick options, lower-latency controller reading, rumble (tried with an Xbox-type controller).
- On-screen FPS counter with an optional detail view.
- In-game button icons for Xbox pads, keyboard and PlayStation pads (seen working in places).
- Modern camera option for right stick and mouse (experimental, off by default).
- Add-ons: modern options can be left out in the installer or the launcher.
- A crash writes a folder in `crash_reports` with `report.txt`, which holds the call chain.
- The launcher takes the game's lettering, logo and icon from your own disc image; nothing of them is in the download.
- Launcher: disc check, settings, renderer choice, shader preparation, settings reset (Shift at start or
  `--reset-pc-settings`), update check (off by default), mod list (not used by the game yet).
- Installer and launcher check the PC and recommend a renderer; only the one you choose is installed.
- Desktop shortcut with an icon made on your PC from your own disc image.
- QUIT TO DESKTOP in the title and pause menus, with a question first; it waits for a running save.

### Known limits
- Not played through; only NVIDIA graphics tested; Windows only.
- No mod loading.
