#pragma once

// Button icons for the Mark of Kri PC port: the game's PlayStation icons are replaced by the buttons of the device
// being played with (Xbox type pad, keyboard and mouse, or the original icons for a PlayStation pad).
//
// mok_controls.cpp decides the device and publishes what every PS2 button is bound to. mok_glyphs.cpp redraws the
// icons in the game's own textures, so they are drawn, scaled and faded by the game exactly like the originals:
//   - ~SQ~ ~EX~ ~TR~ ~CI~ in the game's font sheets (menus, hints, tutorials, combo lists, PC SETTINGS)
//   - the enemy-s/-o/-x/-t sprites over enemies' heads
//   - "R1 BUTTON" and the like in texts
// The originals are only ever kept in memory. PS2X_GLYPHS=0 leaves the game untouched.

#include <cstdint>

class PS2Runtime;

namespace mokglyph
{
    enum class Set : uint8_t
    {
        PlayStation,
        Xbox,
        Keyboard
    };

    constexpr int kButtons = 16; // mokctl::kActUp .. kActSelect

    struct ButtonMap
    {
        Set set = Set::PlayStation;
        bool mouse = false;          // Keyboard set, and the mouse was used last (matters in PC SETTINGS only)
        uint8_t pad[kButtons] = {};  // mokpad::Bit the button is bound to, 0 = none
        int16_t key[kButtons] = {};  // raylib key code, 0 = none
        uint8_t mouseButton[kButtons] = {}; // while the mouse plays: 1 left, 2 right, 3 middle, 4 back, 5 forward; 0 = none
        bool operator==(const ButtonMap &) const = default;
    };

    // Any thread; cheap when nothing changed.
    void publish(const ButtonMap &map);

    // Hooks for the icons (call where the other mok_* hooks are installed).
    void install(PS2Runtime *runtime);
    // Once per game frame, on the game thread.
    void endFrame(uint8_t *rdram, bool settingsOpen);
    // PC SETTINGS is on screen (as of the last frame).
    bool settingsOpen();

    // A line of a hint that is shown with other words. The line is known by its hash only: FNV-1a (64 bit), without
    // the spaces and line ends after it.
    struct HintLine
    {
        uint64_t hash;
        const char *pad;      // with a controller
        const char *keyboard; // with keyboard and mouse
    };
    // The words to show for `text`, or nullptr when it is none of the lines.
    inline const char *replaceHint(const char *text, const HintLine *lines, int count, bool keyboard)
    {
        uint64_t h = 0xcbf29ce484222325ull, hash = h; // hash: up to the last character that is not a space or line end
        for (const char *p = text; *p; ++p)
        {
            h = (h ^ static_cast<unsigned char>(*p)) * 0x100000001b3ull;
            if (*p != ' ' && *p != '\r' && *p != '\n')
                hash = h;
        }
        for (int i = 0; i < count; ++i)
            if (lines[i].hash == hash)
                return keyboard ? lines[i].keyboard : lines[i].pad;
        return nullptr;
    }
}
