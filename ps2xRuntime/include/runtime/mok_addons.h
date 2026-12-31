#pragma once

// Add-ons: the modern PC options a player can leave out. This table is the only list of them:
//   the game      hides and switches off what is not ticked (mok_pc_settings.cpp, mok_controls.cpp)
//   the launcher  does the same and has the Add-ons tab; it includes this file
//   the installer makes its pages from "MarkOfKriLauncher.exe --list-addons <file>" (installer/build_installer.py)
//
// The choice is in pc_settings.ini, one line each: addon.<id>=1 ticked, 0 not. No line means ticked, so files from
// before the add-ons, and add-ons of a later version, work without a change to the file.
//
// Not ticked: the setting has its `base` value, which looks and plays like the original game, and its row is hidden.
// The player's own value stays in the file and is back when the add-on is ticked again.
// Fixes of the port and what every PC game needs (window, monitor, vsync, keys, renderer) are not add-ons.
// Standard library only: the launcher is a program of its own.

#include <array>
#include <cstdlib>
#include <cstring>
#include <string>

namespace mokaddon
{
    struct Addon
    {
        const char *id;     // in pc_settings.ini and for the installer's /ADDONS=. Never change one
        const char *group;  // heading in the launcher, page in the installer. Those of one group stand together
        bool preset;        // ticked in a new install
        const char *needs;  // id of another add-on this one cannot work without, or ""
        bool vulkan;        // does nothing with the OpenGL renderer
        const char *label;
        const char *text;   // one line, no " or $ (NSIS)
    };
    inline constexpr Addon kAddons[] = {
        {"widescreen", "Picture", true, "", false, "Widescreen", "A wider view on 16:9 screens. Ultrawide 21:9 and 32:9 are experimental."},
        {"resolution", "Picture", true, "", false, "Higher resolution", "Draws the 3D world with up to 4 times the pixels each way."},
        {"smoothing", "Picture", true, "", false, "Smooth edges and sharpening", "Anti-aliasing, sharpening and cleaner enlarging of the picture."},
        {"textures", "Picture", true, "", false, "Sharper textures", "Clearer floors and walls at an angle (anisotropic filtering)."},
        {"hdr", "Picture", false, "", false, "HDR", "For HDR monitors. Turn on HDR in Windows, then in the settings of the game."},
        {"ray_tracing", "Picture", false, "resolution", true, "Ray tracing (experimental)", "Softer shading, shadows, reflections. Needs a graphics card with ray tracing."},
        {"high_fps", "Motion and controls", false, "resolution", true, "More than 60 pictures a second", "90 to 240, for fast monitors. With ray tracing it starts at 60: not both at once."},
        {"frame_generation", "Motion and controls", false, "resolution", true, "Frame generation (AMD FSR)", "Makes 120 pictures a second out of 60. Needs a monitor of 120 Hz or more."},
        {"modern_camera", "Motion and controls", false, "", false, "Modern camera", "The right stick or the mouse turns the camera."},
        {"button_icons", "Motion and controls", true, "", false, "Button icons", "Shows the buttons of your controller or keyboard, not only PlayStation's."},
        {"fps_counter", "Motion and controls", false, "", false, "FPS counter", "Shows the frame rate in a corner of the screen."},
    };
    inline constexpr int kCount = static_cast<int>(sizeof(kAddons) / sizeof(kAddons[0]));

    // The pc_settings.ini settings that belong to add-ons.
    struct Setting
    {
        const char *key;
        const char *addon;
        const char *other; // a second add-on that is enough as well, or ""
        int first;         // values from here on belong to the add-on; 0 = all of them, so the whole row goes
        int base;          // without the add-on
        int start;         // when the add-on is ticked and the player has chosen nothing yet; State::start has the exceptions
    };
    inline constexpr Setting kSettings[] = {
        {"display.aspect", "widescreen", "", 0, 1, 0},
        {"display.movies", "widescreen", "", 0, 1, 0},
        {"display.hud", "widescreen", "", 0, 0, 0},
        {"display.resolution", "widescreen", "", 7, 0, 0}, // the ultrawide window sizes
        {"graphics.render_res", "resolution", "", 0, 0, 1},
        {"graphics.auto_res", "resolution", "smoothing", 0, 0, 1}, // supersampling goes lower with it too
        {"graphics.aa", "smoothing", "", 0, 0, 2},
        {"graphics.sharpen", "smoothing", "", 0, 0, 0},
        {"display.filter", "smoothing", "", 0, 0, 2},
        {"graphics.aniso", "textures", "", 0, 0, 3},
        {"graphics.hdr", "hdr", "", 0, 0, 0}, // off until chosen: it needs HDR on in Windows
        {"graphics.hdr_peak", "hdr", "", 0, 0, 0},
        {"graphics.hdr_paper", "hdr", "", 0, 0, 0},
        {"graphics.hdr_gamma", "hdr", "", 0, 0, 0},
        {"graphics.rt_occlusion", "ray_tracing", "", 0, 0, 1}, // the lightest
        {"graphics.rt_shadows", "ray_tracing", "", 0, 0, 0},
        {"graphics.rt_reflections", "ray_tracing", "", 0, 0, 0},
        {"graphics.frame_rate", "high_fps", "", 2, 1, 3}, // 120. 30 and 60 are always there; the original game makes 60
        {"graphics.frame_generation", "frame_generation", "", 0, 0, 1},
        {"controls.modern_camera", "modern_camera", "", 0, 0, 1},
        {"controls.camera_speed_x", "modern_camera", "", 0, 100, 100},
        {"controls.camera_speed_y", "modern_camera", "", 0, 100, 100},
        {"controls.camera_invert", "modern_camera", "", 0, 0, 0},
        {"controls.mouse_sensitivity", "modern_camera", "", 0, 100, 100},
        {"controls.mouse_left", "modern_camera", "", 0, 1, 1},
        {"controls.mouse_right", "modern_camera", "", 0, 5, 5},
        {"controls.mouse_middle", "modern_camera", "", 0, 6, 6},
        {"controls.mouse_back", "modern_camera", "", 0, 3, 3},
        {"controls.mouse_forward", "modern_camera", "", 0, 2, 2},
        {"controls.button_icons", "button_icons", "", 0, 2, 0}, // 2 = PlayStation, as in the game
        {"fps_counter", "fps_counter", "", 0, 0, 1},
    };

    // Ray tracing was one setting, graphics.ray_tracing: 0 off, 1 occlusion, 2 and shadows, 3 and reflections. The old line
    // counts only in a file with none of the new ones, and is left out when the settings are saved.
    inline constexpr char kOldRayTracing[] = "graphics.ray_tracing";
    inline constexpr const char *kRayTracing[] = {"graphics.rt_occlusion", "graphics.rt_shadows", "graphics.rt_reflections"};
    inline int fromOldRayTracing(int old, int feature) { return old > feature ? 1 : 0; } // feature: index into kRayTracing

    inline int indexOf(const char *id)
    {
        for (int i = 0; i < kCount; ++i)
            if (std::strcmp(kAddons[i].id, id) == 0)
                return i;
        return -1;
    }
    inline const Setting *settingOf(const char *key)
    {
        for (const Setting &s : kSettings)
            if (std::strcmp(s.key, key) == 0)
                return &s;
        return nullptr;
    }

    struct State
    {
        std::array<bool, kCount> ticked;

        State() { ticked.fill(true); }

        // One line of pc_settings.ini. Anything but addon.<id> is left alone.
        void readLine(const std::string &key, const std::string &value)
        {
            const size_t a = key.find_first_not_of(" \t"), b = key.find_last_not_of(" \t");
            if (a == std::string::npos || key.compare(a, 6, "addon.") != 0)
                return;
            if (const int i = indexOf(key.substr(a + 6, b - a - 5).c_str()); i >= 0)
                ticked[static_cast<size_t>(i)] = std::atoi(value.c_str()) != 0;
        }

        // Ticked, and so is what it needs.
        bool on(const char *id) const
        {
            const int i = indexOf(id);
            return i >= 0 && ticked[static_cast<size_t>(i)] && (!kAddons[i].needs[0] || on(kAddons[i].needs));
        }
        void set(const char *id, bool tick) // and what goes with it
        {
            const int i = indexOf(id);
            if (i < 0)
                return;
            ticked[static_cast<size_t>(i)] = tick;
            if (tick && kAddons[i].needs[0])
                set(kAddons[i].needs, true);
            for (int d = 0; !tick && d < kCount; ++d)
                if (std::strcmp(kAddons[d].needs, id) == 0)
                    ticked[static_cast<size_t>(d)] = false;
        }

        bool allowed(const Setting &s) const { return on(s.addon) || (s.other[0] && on(s.other)); }
        // Whether the row is shown at all.
        bool shows(const char *key) const
        {
            const Setting *s = settingOf(key);
            return !s || s->first > 0 || allowed(*s);
        }
        // How many of a row's `count` values can be chosen.
        int choices(const char *key, int count) const
        {
            const Setting *s = settingOf(key);
            return !s || s->first == 0 || s->first >= count || allowed(*s) ? count : s->first;
        }
        // The value to begin with, where the player has none.
        int start(const Setting &s) const
        {
            // Frame generation makes its 120 out of 60 itself, and without it ray tracing does not work above 60.
            if (std::strcmp(s.key, "graphics.frame_rate") == 0 && (on("frame_generation") || on("ray_tracing")))
                return s.base;
            return allowed(s) ? s.start : s.base;
        }
        bool wantsVulkan() const
        {
            for (const Addon &a : kAddons)
                if (a.vulkan && on(a.id))
                    return true;
            return false;
        }
        // The value that counts, for the value in the file.
        int value(const char *key, int stored) const
        {
            const Setting *s = settingOf(key);
            return !s || stored < s->first || allowed(*s) ? stored : s->base;
        }
    };
}
