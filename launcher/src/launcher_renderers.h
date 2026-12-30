// The renderers: what this copy of the game has (ps2EntryRunner.renderers), what this PC can run (MokPcCheck.exe) and how
// to change what is installed (kit\mokbuild.py renderer). The list itself: mok_renderers.h, shared with the game.
#pragma once

#include "launcher_core.h"
#include "launcher_sys.h"

#include <array>

namespace mokl
{
struct PcCheck
{
    struct One
    {
        bool usable = false;
        std::string reason; // why not, or what it runs on
        std::string gpu;
    };
    bool known = false; // false: no answer, so nothing may be greyed or advised because of it
    std::string recommended, reason, notes;
    std::string cards;  // the graphics cards, only to notice another one
    bool rayTracing = false, frameGeneration = false;
    std::array<One, mokrenderer::kCount> renderers;

    bool usable(int id) const { return !known || (id >= 0 && renderers[static_cast<size_t>(id)].usable); }
};
PcCheck parsePcCheck(const std::string &ini);
// Runs MokPcCheck.exe, which ends by itself; a second limit here. Takes a second or two: not on the window's thread.
PcCheck runPcCheck(const fs::path &exe);
// The same answer in the form the settings rows use; from probeVulkan() when the check gave none.
VulkanProbe vulkanFrom(const PcCheck &pc);

// The renderer this start of the game should use: the wanted one, or another installed one when the check says that the
// wanted one cannot run here.
int rendererToStart(int wanted, unsigned built, const PcCheck &pc);

// What to tell the player, "" for nothing. urgent: the game would draw with the processor although it need not.
struct RendererAdvice
{
    std::string text;
    bool urgent = false;
};
RendererAdvice rendererAdvice(int wanted, unsigned built, const PcCheck &pc, const std::string &lastCards);

// The last run of the game found no renderer for the graphics card (its log, not older than the program): what it says, or "".
std::string rendererFailure(const fs::path &log, const fs::path &runnerExe);

// The install's own Python and engine; empty for a copy built from source, where MOK_RENDERERS decides.
struct RendererKit
{
    fs::path python, engine;
    unsigned available = 0u; // what can be put in
    explicit operator bool() const { return available != 0u; }
};
RendererKit rendererKit(const fs::path &runnerExe);
std::wstring rendererCommand(const RendererKit &kit, unsigned set);
// The engine's answer: "" when it worked, else why not.
std::string rendererCommandError(const std::string &output, unsigned long exitCode);

bool writeRendererList(const fs::path &file); // for installer/build_installer.py: id, word, label, 1 = in this version
int runRendererSelfTest(const fs::path &dir, std::string &log);
} // namespace mokl
