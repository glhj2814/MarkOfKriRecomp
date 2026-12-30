// Mark of Kri launcher: the game's own lettering, logo and icon, read from the player's disc image. No GUI.
//
// Everything stays in memory except the icon, which Windows wants as a file. Nothing of it is in the launcher or the
// repository: without the image, or when anything in it is not as expected, the launcher keeps its own look.
#pragma once

#include "launcher_art.h"

#include <cstdint>
#include <filesystem>
#include <vector>

namespace mokl
{
namespace fs = std::filesystem;

struct GameLook
{
    std::vector<unsigned char> font; // a TrueType font traced from the menu's letters; lower case: small capitals
    std::vector<unsigned char> logo; // RGBA, logoW x logoH, cut to its edges, the black around it see-through
    int logoW = 0, logoH = 0;
    std::vector<unsigned char> icon; // a whole .ico file: the logo's first letter
    bool native = false; // art is there: everything looks like the game's menus
    GameArt art;
};

// Reads about 600 KB of the image. False (and an empty look) when a part is missing or damaged.
bool loadGameLook(const fs::path &iso, GameLook &look);
// Writes it if the file does not have this content yet.
bool writeGameIcon(const GameLook &look, const fs::path &file);
// Where the launcher keeps the icon: beside the executable taken from the disc, a folder that is never published.
fs::path gameIconPath(const fs::path &elf);

// The parts, for the self-test.
struct GameLetter
{
    unsigned char code = 0;
    int w = 0, h = 0;
    std::vector<float> cover; // w x h, 0..1
};
std::vector<unsigned char> makeFont(const std::vector<GameLetter> &letters);
uint32_t archiveNameHash(const char *name);
} // namespace mokl
