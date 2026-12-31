<p align="center">
  <img src="docs/images/banner.svg" alt="The Mark of Kri, unofficial PC port. Bring your own copy of the game." width="100%">
</p>

# The Mark of Kri - native PC port (alpha)

<p align="center">
  <a href="CHANGELOG.md"><img src="docs/images/badge-version.svg" alt="Version 0.1.3-alpha" height="32"></a>
  <a href="#set-it-up"><img src="docs/images/badge-windows.svg" alt="Windows" height="32"></a>
  <a href="LICENSE.md"><img src="docs/images/badge-license.svg" alt="Licence: GPL-3.0" height="32"></a>
  <a href="#set-it-up"><img src="docs/images/badge-own-copy.svg" alt="Bring your own copy" height="32"></a>
</p>

**Unofficial fan project. Bring your own copy of the game:** no game files are included. Not affiliated with or endorsed by
Sony Interactive Entertainment or the developers of the game. All trademarks belong to their owners.

The Mark of Kri (PlayStation 2, 2002) as a native Windows program. The game's own code is recompiled for your PC, so there is no
emulator to set up. It adds a sharper picture, higher frame rates, modern controls, a launcher and an installer.

This is an alpha (0.1.3-alpha): the game has not been played through from start to finish, most of the new
options are lightly tested, and bugs and crashes are to be expected.

**Coming in the future: Linux and Steam Deck.** The port runs on Windows for now.

<p align="center"><img src="docs/images/screenshots/sunset.jpg" alt="Rau running with his sword drawn at sunset" width="100%"></p>

<table>
  <tr>
    <td width="50%"><img src="docs/images/screenshots/xbox-buttons.jpg" alt="A fight by the sea, with Xbox buttons over the enemies"><br><sub>Xbox buttons over the enemies</sub></td>
    <td width="50%"><img src="docs/images/screenshots/bridge-fight.jpg" alt="Rau facing several enemies in front of a bridge"><br><sub>A fight in front of the bridge</sub></td>
  </tr>
  <tr>
    <td><img src="docs/images/screenshots/temple-square.jpg" alt="Rau running across a temple square by the sea"><br><sub>The temple by the sea</sub></td>
    <td><img src="docs/images/screenshots/snow.jpg" alt="Kuzo landing on Rau's arm in the snow"><br><sub>Kuzo comes back to Rau</sub></td>
  </tr>
  <tr>
    <td><img src="docs/images/screenshots/launcher.jpg" alt="The launcher, in the look of the game's menus"><br><sub>The launcher</sub></td>
    <td><img src="docs/images/screenshots/pc-settings.jpg" alt="The PC settings inside the game's own menu"><br><sub>PC settings inside the game</sub></td>
  </tr>
</table>

<p align="center"><sub>The pictures from the game are unedited, taken at 4x render resolution with SMAA, on Vulkan.</sub></p>

<p align="center"><img src="docs/images/divider.svg" alt="" width="640"></p>

## The original and this port

| | PlayStation 2 | This port |
|---|---|---|
| Resolution | the console's | up to 4x, with 5x, 6x and 8x as untested options |
| Shape of the picture | 4:3 | 16:9 or 4:3, ultrawide experimental |
| Frame rate | 60 | 60, 90, 120 or 144; 240 and unlocked experimental |
| Edges and textures | as they are | SMAA, SSAA, sharpening, anisotropic filtering |
| Light | as it is | HDR, and experimental ray tracing |
| Controls | DualShock 2 | Xbox and PlayStation pads, keyboard and mouse, all remappable |
| Button pictures | PlayStation | Xbox, PlayStation or keyboard, whatever you play with |
| Camera | the game's own | the game's own, or one you turn yourself |
| Settings | the game's Options | a launcher, and PC settings inside the game's menus |

<p align="center"><img src="docs/images/divider.svg" alt="" width="640"></p>

## Everything that is new

*Experimental* means it works in the places tried, on one NVIDIA graphics card, and is off unless you turn it on.

### Picture
- **HDR output**, with your own peak brightness, paper white and gamma (needs Windows HDR on)
- **Ray tracing**, built in with no extra download: soft shading, shadows and water reflections, each with its own switch
  (*experimental*, Vulkan, needs a graphics card with ray tracing; at 30 and 60 fps, also with frame generation)
- **Render resolution up to 4x** the original each way, and 5x, 6x and 8x as untested options for high-end graphics cards
- **Anti-aliasing**: SMAA for a light touch, or SSAA for the cleanest edges
- **AMD CAS sharpening**, and **anisotropic filtering** for clear floors and walls at an angle
- **Three ways to enlarge the picture**: smooth, sharp pixels or high quality
- **16:9 widescreen** that shows more of the world, or the original 4:3. Ultrawide 21:9 and 32:9 is *experimental* and was never tried on such a screen
- **Menus and HUD in their original shape** in widescreen, if you do not want them stretched
- Movies fill the screen or keep their original 4:3, and the black bars of cutscenes no longer stop just short of the screen edge

### Smoothness and speed
- **90, 120 and 144 fps** with extra pictures between the game's own, while the game keeps its normal speed (Vulkan, with small dips)
- **240 fps and unlocked** (*experimental*, Vulkan; does not hold in busy places)
- **Frame generation** from 60 to 120 with AMD FSR (*experimental*, Vulkan)
- **Automatic resolution** that steps down while the graphics card falls behind, then goes back up
- **Graphics presets**: Low, Medium, High and Ultra, your own mix, or an automatic choice for your PC that says why it chose what it did
- **Two renderers**: OpenGL with Direct3D 11, the better tested one, or Vulkan (*experimental*)
- The work is spread over several processor cores, and the graphics work is done on your graphics card

### Modern controls
- **Xbox buttons in the game**: prompts, menus and the marks over enemies show A, B, X and Y on an Xbox pad, keys on a keyboard, or the
  original PlayStation icons. They change with the device you use. Some prompts may still show the old ones
- **Modern camera** on the right stick or the mouse (*experimental*)
- **Everything can be remapped**: controller, keyboard and mouse
- **Fine tuning**: dead zone, sensitivity, inverted and swapped sticks, trigger press point, and how far to tilt the stick for walking
- **Vibration** on Xbox-type controllers

### Sound and movies
- **Audio page**: master volume, movie volume, and silence while another window is in front
- **The 989 Studios video** plays at the start. It is on the disc, but the original never shows it
- **Start skips every movie**

### Launcher and menus
- **A launcher in the look of the game's own menus**, with mist, scroll, lettering and quiet menu sounds read from your own
  disc; the sounds can be switched off
- **PC settings inside the game**, in its title and pause menus: Display, Graphics, Audio and Controls
- **Updates from the launcher**, when you ask for them: it downloads the new setup, checks it, and puts the old version back if the update does not finish
- **Report a crash with one button**: the launcher shows the text, then opens GitHub with it filled in. Nothing is sent by itself
- **Windowed, borderless or exclusive fullscreen**, choice of monitor, VSync, and an FPS counter with details
- **Quit to Desktop** in the title and pause menus, which waits for a running save
- **A way back**: hold Shift while the launcher or the game starts, and it offers to reset all settings

### Easy to set up
- **Installer and launcher in one download**. The setup program checks your disc image and your PC, recommends a renderer and
  builds the game. Nothing else has to be installed
- **Add-ons**: 11 modern options to pick or leave out, during setup or later in the launcher
- **Saves and settings stay** when you update or uninstall, unless you tick them for removal

The [changelog](CHANGELOG.md) has every change by version, and [docs/PLAYING.md](docs/PLAYING.md) says how well each feature has been tested.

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

**Good to know:** a usual install leaves out HDR, ray tracing, more than 60 fps, frame generation, the modern camera and the FPS counter.
Tick them in the setup program, or add them later in the launcher. Ray tracing, more than 60 fps and frame generation also need the Vulkan renderer.

**Updating:** from 0.1.3-alpha on, the launcher can install new versions. From an older version, run the new setup program once over it.

Keys, settings and known issues are in [docs/PLAYING.md](docs/PLAYING.md). To build the port from its source instead, see
[BUILDING.md](BUILDING.md).

<p align="center"><img src="docs/images/divider.svg" alt="" width="640"></p>

## License

This port is free software under the **GNU General Public License v3.0**. The full text is in [LICENSE.md](LICENSE.md). You may use,
change and share it. If you share a changed version, share its source under the same license.

Made by glhj2814 with [Claude](https://claude.com/claude-code), Anthropic's AI model, which wrote much of the code.

It is built on [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and contributors, under the same license. Other people's work in it
is listed in [CREDITS.md](CREDITS.md) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

The license covers the port only, not The Mark of Kri itself. The game belongs to its owners, and no game files are included.
