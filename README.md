<p align="center">
  <img src="docs/images/banner.svg" alt="The Mark of Kri, unofficial PC port. Bring your own copy of the game." width="100%">
</p>

# The Mark of Kri - native PC port (alpha)

<p align="center">
  <a href="CHANGELOG.md"><img src="docs/images/badge-version.svg" alt="Version 0.1.3-alpha" height="32"></a>
  <a href="#set-it-up"><img src="docs/images/badge-windows.svg" alt="Windows" height="32"></a>
  <a href="LICENSE"><img src="docs/images/badge-license.svg" alt="Licence: GPL-3.0" height="32"></a>
  <a href="#set-it-up"><img src="docs/images/badge-own-copy.svg" alt="Bring your own copy" height="32"></a>
</p>

**Unofficial fan project. Bring your own copy of the game:** no game files are included. Not affiliated with or endorsed by
Sony Interactive Entertainment or the developers of the game. All trademarks belong to their owners.

The Mark of Kri for the PlayStation 2, running as a native Windows program with modern PC options. This is an alpha
(0.1.3-alpha): the game has not been played through from start to finish, most of the new
options are lightly tested, and bugs and crashes are to be expected.

<p align="center"><img src="docs/images/divider.svg" alt="" width="640"></p>

## What is new compared with the original game

"Experimental" means it works in the places tried, on one NVIDIA graphics card, and is off unless you turn it on.

### Highlights

**Picture**
- **HDR output**, with your own peak brightness and paper white (needs Windows HDR on)
- **Built-in ray tracing**: soft shading, shadows and water reflections, with no extra download (experimental, Vulkan)
- **Frame generation** from 60 to 120 with AMD FSR (experimental, Vulkan)
- **Anti-aliasing**: SMAA for a light touch, or SSAA for the cleanest edges
- **Render resolution up to 4x the original**, and 5x, 6x and 8x as untested options for high-end graphics cards
- **Menus and HUD in their original shape** in widescreen, if you do not want them stretched
- **Sharp textures**: AMD CAS sharpening, anisotropic filtering and a choice of upscaling filters

**Modern controls**
- **Xbox buttons in the game**: prompts, menus and the marks over enemies show A, B, X and Y on an Xbox pad, keys on a keyboard, or the
  original PlayStation icons. They change with the device you use. Some prompts may still show the old ones
- **Modern camera** on the right stick or the mouse, off unless you turn it on (experimental)
- **Everything can be remapped**: controller, keyboard and mouse, with settings for sensitivity, dead zone and inverted sticks
- **Vibration** on Xbox-type controllers

**Performance**
- **Automatic resolution** that steps down while the graphics card falls behind, then goes back up
- **Graphics presets** from Low to Ultra, with an automatic choice for your PC
- **Two renderers**: OpenGL with Direct3D 11, or Vulkan (experimental)

**Made to feel like the game**
- **PC settings inside the game's own menus**, in the game's own look
- **A launcher styled after the game's menus**, with mist, scroll and lettering read from your own disc
- **Audio page**: master volume, movie volume, and silence while another window is in front
- **The 989 Studios video** plays at the start. It is on the disc, but the original never shows it

**Easy to set up**
- **Installer and launcher in one download**: one setup program builds the game from your disc, then opens the launcher, where
  you play, change settings and switch renderers
- **Updates from the launcher**: it downloads the new setup, checks it, and puts the old version back if the update does not finish
- **Report a crash with one button**: the launcher shows the text, then opens GitHub with it filled in. Nothing is sent by itself
- **Add-ons**: leave out the modern options you do not want, during setup or later in the launcher

### Also new

- 16:9 widescreen, or the original 4:3. Ultrawide (21:9, 32:9) is experimental and was never tried on such a screen
- 90, 120 and 144 fps instead of the original's 60, with small dips (Vulkan)
- 240 fps and unlocked (experimental, Vulkan; does not hold in busy places)
- Borderless and exclusive fullscreen, choice of monitor, VSync, FPS counter
- Quit to Desktop, skipping of all movies, and a crash report if something goes wrong

<p align="center"><img src="docs/images/divider.svg" alt="" width="640"></p>

## Set it up

You need:
- 64-bit Windows 10 (version 1903 or later) or Windows 11
- A Direct3D 11 graphics card and a fast processor. Only NVIDIA cards have been tested
- About 1.5 GB of free space and 4 GB of free memory
- Your own disc image of the **USA version (SCUS-97140)** as a plain `.iso`

Then:
1. Download `MarkOfKri_Setup_0.1.3-alpha.exe` from the [Releases page](https://github.com/glhj2814/MarkOfKriRecomp/releases).
   It is not signed, so Windows may warn about it. Its SHA-256 is in the release text, so you can check your download.
2. Start it and choose your disc image. Pick the renderer and the add-ons you want. It needs no administrator rights and downloads nothing.
3. It builds the game on your PC. That took about 3 minutes on one fast PC and can take much longer on others. Do not share the built game:
   it contains code made from your copy.
4. Press PLAY in the launcher. The first start prepares the graphics and takes longer than later ones.

Saves and settings are kept when you update or uninstall, unless you tick them for removal.

Keys, settings and known issues are in [docs/PLAYING.md](docs/PLAYING.md). To build the port from its source instead, see
[BUILDING.md](BUILDING.md).
