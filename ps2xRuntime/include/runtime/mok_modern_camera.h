#pragma once

// Modern camera for the Mark of Kri PC port (controls.modern_camera, off by default): the right stick turns the
// camera around the player, and L1 (LB) held with the right stick does the game's own targeting sweep.
// The mouse does both too: raw movement as an angle, and as the targeting stick while L1 is held.
// Off, the pad and the camera are exactly the game's. Design and guest addresses: audits/modern_camera/DESIGN.md.

#include <cstdint>

class PS2Runtime;

namespace mokcam
{
    struct Options
    {
        bool enabled = false;
        float speedX = 1.0f, speedY = 1.0f; // 1 = normal
        bool invertX = false, invertY = false;
        float mouse = 1.0f; // mouse sensitivity, 1 = 0.05 degrees per count
    };

    // Camera hooks (call where the other mok_* hooks are installed).
    void install(PS2Runtime *runtime);

    // The pad as the game is about to read it (called by mokctl::readPad). `buttons` is the PS2's active-low mask;
    // gameX/gameY is the right stick for the game, stickX/stickY the same stick before INVERT RIGHT STICK, for the
    // camera. Takes the stick, or L1, away from the game where the camera needs them.
    void filterPad(uint16_t &buttons, float &gameX, float &gameY, float stickX, float stickY, const Options &options);

    // Mouse. The pointer is held, and hidden, only while the game is played with the modern camera in the window in
    // front; not in PC SETTINGS, pause and title menus, movies and loading. See mok_modern_camera_mouse.h.
    constexpr int kMouseButtons = 5; // left, right, middle, back, forward
    // Window thread, once per window frame, with the game's window (HWND). True: hide the pointer.
    bool windowFrame(void *window);
    bool mouseCaptured();
    // The modern camera is switched on and its hooks are in place. Any thread.
    bool enabled();
    // Bit per button, held or pressed since the last call; 0 unless the pointer is held.
    uint32_t mouseButtons();
    // How far the mouse has moved for the camera or for targeting, in counts; only goes up.
    uint32_t mouseTravel();
}
