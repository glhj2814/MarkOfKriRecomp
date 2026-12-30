#pragma once
// What the window side needs from PC Settings to present without OpenGL. Implemented in mok_pc_settings.cpp;
// used by mok_vk_game.cpp only. Window thread only.
struct Rectangle;

namespace mokpc
{
    // renderer=vulkan in pc_settings.ini (default opengl); PS2X_RENDERER=opengl|vulkan overrides it.
    bool rendererVulkan();

    // The Graphics page and HDR settings as presentFrame() and hdrFrameEnd() use them.
    struct PresenterSettings
    {
        int upscale = 0;       // 0 smooth (bilinear), 1 sharp pixels, 2 high quality (bicubic)
        int aa = 0;            // 0 off, 2 SMAA, 3.. supersampling (needs no pass of its own)
        float sharpen = 0.0f;  // CAS strength 0 / 0.3 / 0.6 / 1.0
        bool vsync = true;
        bool hdr = false;      // wanted, and Windows HDR is on for the window's monitor
        float paperNits = 200.0f;
        float peakRatio = 1.0f; // peak / paper, with the PC SETTINGS menu fade applied
        float knee = 0.55f;
        bool srgbCurve = true;
    };
    // Once per frame: re-checks the monitor's HDR state every 60 calls and advances the menu fade.
    PresenterSettings presenterSettings();
}
