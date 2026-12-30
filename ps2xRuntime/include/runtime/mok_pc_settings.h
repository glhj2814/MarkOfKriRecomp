#pragma once

// PC Settings for the Mark of Kri port.
//
// The settings pages are drawn by the game itself: when the game loads its own menu scripts
// (Scripts\m_Pause.txt for the pause menu, Scripts\shell.txt for the title screen) from the
// player's disc image, the port adds a PC SETTINGS entry and appends its pages, written in the
// game's script language. The pages talk to the port through script lines of the form
// "Print Pc<Command>", which the port answers natively. Nothing is written into the game's files
// or its memory card save: settings live in pc_settings.ini next to the game.

#include <cstdint>
#include <string>

class PS2Runtime;
struct Texture;
struct Rectangle;

namespace mokpc
{
    // Loads pc_settings.ini (call before the window is created).
    void loadSettings();

    // Every setting back to its default (display, graphics, renderer, controls), as the launcher's reset does:
    // the old file is copied to pc_settings.ini.bak first (no copy, no reset) and lines the port does not know are
    // kept. Call before loadSettings. `message` says what happened.
    bool resetSettings(std::string &message);

    // Window size to create at start-up.
    void initialWindowSize(int &width, int &height, bool &vsync);

    // Installs the script, command, widescreen and movie hooks.
    void install(PS2Runtime *runtime);

    // Presenter side (main/window thread only).
    void presenterApply(Texture &frameTexture);
    // Draws the frame (src part of the texture) into dst with the Graphics page's passes:
    // anti-aliasing and sharpening at the PS2 resolution, then the chosen upscaling filter.
    void presentFrame(Texture &frameTexture, const Rectangle &src, const Rectangle &dst);

    // HDR (Graphics page): call right after BeginDrawing and right before EndDrawing. When HDR is on
    // the frame is drawn into an SDR composite, mapped to HDR and presented through DXGI.
    void hdrFrameBegin();
    void hdrFrameEnd(bool vsync);
    bool hdrActive();
    // PS2X_GFX_SELFCHECK=1: compiles every Graphics page shader after the window opens, logs the
    // results and returns true (the caller exits without starting the game).
    bool shaderSelfCheck();
    // The VSYNC setting (with HDR on, the GL swap interval is 0 and DXGI does the vsync).
    bool vsyncSetting();
    // Destination rectangle for the game picture inside a screen of the given size.
    Rectangle presentRect(float screenWidth, float screenHeight);
    // Feeds the mouse to the menu, given where the picture is drawn.
    void presenterInput(const Rectangle &pictureRect);

    // 16:9 picture (widescreen) currently wanted.
    bool widescreen();

    // Called for every movie picture the MPEG decoder hands to the game; while pictures keep
    // coming the screen shows the movie at its own 4:3.
    void noteMovieFrame();
}
