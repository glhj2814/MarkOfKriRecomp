// Mark of Kri launcher: icons for the desktop shortcut, drawn from the art on the player's own disc. No GUI.
//
// The source holds file names, places and drawing code only. The icon is made on the player's PC and stays there.
#pragma once

#include <filesystem>
#include <vector>

namespace mokl
{
enum class ShortcutDesign
{
    Emblem,  // the sign behind the title of the main menu, in the menu's colours (the one the user chose)
    Raven,   // the bird emblem of the map on a sun with the tattoo's flames
    Mark,    // the whole Mark in a gold frame, sword and axe behind it
    Warrior, // Rau in front of a round frame, his sword on his back
    Scroll,  // the scroll of the memory card with the middle of the Mark, a sword behind it
};
constexpr int kShortcutDesigns = 5;
const char *shortcutDesignName(ShortcutDesign design); // "emblem", "raven", "mark", "warrior", "scroll"

// source: the disc image, BARB.WAD itself or a folder that holds BARB.WAD. ico: a whole .ico file with 16, 20, 24, 32,
// 40, 48, 64, 128 and 256 pixels; the same disc gives the same bytes. Takes about a second and about 100 MB for that
// time. False (and an empty ico) when a part is missing, damaged or not what is expected: use GameLook::icon then.
bool makeShortcutIcon(const std::filesystem::path &source, ShortcutDesign design, std::vector<unsigned char> &ico);
} // namespace mokl
