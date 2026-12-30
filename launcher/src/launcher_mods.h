// Mark of Kri launcher: the mods/ folder beside the game, its enable/order list. No GUI.
// The game runtime does not read mods yet; this only records the user's choice.
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace mokl
{
namespace fs = std::filesystem;

struct ModEntry
{
    std::string name; // UTF-8 folder or file name inside mods/
    bool enabled = false;
    bool present = true;
    bool folder = false;
};
constexpr const char *kModListFile = "mods.txt"; // inside mods/

// The saved list (in order, first = highest priority) followed by newly found folders and .zip / .pak
// files, which start disabled. Listed mods that are gone stay in the list with present = false.
std::vector<ModEntry> scanMods(const fs::path &modsDir);
bool saveMods(const fs::path &modsDir, const std::vector<ModEntry> &mods);
// Moves mods[index] up (delta -1) or down (+1); false at the ends.
bool moveMod(std::vector<ModEntry> &mods, size_t index, int delta);
} // namespace mokl
