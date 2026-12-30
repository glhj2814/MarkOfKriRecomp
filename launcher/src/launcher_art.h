// Mark of Kri launcher: the pictures and sounds of the game's own menus, read from the player's disc image. No GUI.
//
// Everything stays in memory. None of it is in the launcher or the repository. Every file is taken as possibly damaged:
// what is not as expected gives false, never a crash.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mokl
{
struct ArtPicture
{
    int w = 0, h = 0;
    std::vector<unsigned char> rgba;
};

// The scroll that the title menu's questions are written on: the game's own model, seen from the front.
struct ScrollCorner
{
    float x = 0, y = 0; // 0 to 1 across the scroll, y down
    float u = 0, v = 0;
    std::array<unsigned char, 3> colour{};
};
struct ScrollTriangle
{
    int part = 0; // which of the scroll's textures
    std::array<ScrollCorner, 3> corner;
};

struct GameArt
{
    ArtPicture sign;                   // the tattoo in the mist behind the title
    std::array<ArtPicture, 4> scroll;  // its textures
    std::vector<ScrollTriangle> paper; // from back to front
    ArtPicture tick, square, cross, triangle, circle; // out of the menu's sheet of letters
    ArtPicture bar;                    // the red and gold band
    ArtPicture pointer;                // the sword of the weapon display, 32 x 32
    std::vector<unsigned char> move, choose; // whole .wav files, short and quiet; empty: no sound
};

using GameFile = std::function<bool(const std::string &name, std::vector<unsigned char> &content)>;
// About 270 KB. False when a picture is missing or not as expected; sounds and pointer may be missing.
bool readGameArt(const GameFile &file, GameArt &art);

// The title's mist. It is not a picture on the disc: the game works it out for each frame, and so does this.
void makeMist(double seconds, ArtPicture &mist);

// Larger by whole steps, smooth; for textures made for a television.
ArtPicture enlarge(const ArtPicture &p, int times);
} // namespace mokl
