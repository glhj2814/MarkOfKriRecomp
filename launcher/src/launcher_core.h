// Mark of Kri launcher: settings files, shader-preparation stamp and self-test (no GUI, no Win32 UI).
#pragma once

#include "launcher_controls.h"
#include "mok_addons.h"
#include "mok_presets.h"
#include "mok_renderers.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace mokl
{
namespace fs = std::filesystem;

// UTF-8 <-> path helpers (ini files store paths as UTF-8).
std::string toUtf8(const fs::path &p);
fs::path fromUtf8(const std::string &s);

// ---------------------------------------------------------------------------------------------
// key=value file that keeps every line it does not change (comments, keys it does not know).
// ---------------------------------------------------------------------------------------------
class IniFile
{
public:
    bool load(const fs::path &file); // false if the file could not be opened (the object is then empty)
    bool save(const fs::path &file) const;
    std::optional<std::string> get(const std::string &key) const;
    void set(const std::string &key, const std::string &value); // replaces the first match or appends
    void remove(const std::string &key);
    std::vector<std::string> &lines() { return m_lines; }
    const std::vector<std::string> &lines() const { return m_lines; }

private:
    std::vector<std::string> m_lines;
};

// ---------------------------------------------------------------------------------------------
// pc_settings.ini: the options the launcher shows. Keys, defaults, ranges and value meanings are
// those of the g_values / kKeys table in ps2xRuntime/src/lib/mok_pc_settings.cpp.
// ---------------------------------------------------------------------------------------------
// Launcher tabs. The game's PC SETTINGS pages are DISPLAY (Display tab) and GRAPHICS (Graphics +
// HDR tabs); its RESET TO DEFAULTS works per game page, and so does the launcher's.
enum class SettingTab
{
    Display,
    Graphics,
    Hdr,
    Audio,
};
// Pages of the game's PC SETTINGS, each with its own RESET TO DEFAULTS.
constexpr int kDisplayPage = 0, kGraphicsPage = 1, kAudioPage = 2;
struct DisplayOption
{
    const char *key;   // pc_settings.ini key
    const char *label; // shown in the launcher (the game's row label)
    int def;           // default (mok_pc_settings.cpp kKeys)
    std::vector<const char *> choices; // index = stored value; clamp range is 0..choices-1; null = not used
    const char *help;
    SettingTab tab = SettingTab::Display;
    bool experimental = false; // the whole option is experimental in the game
    int gamePage = kDisplayPage; // the page of the game that resets it
};
// Every key of the game's kKeys table, in the order the game's pages show them.
const std::vector<DisplayOption> &displayOptions();
int optionIndexOf(const char *key); // -1 when unknown
bool isRayTracing(const std::string &key); // one of the three graphics.rt_ settings
// Choice values that are experimental in the game (display.aspect=2 ULTRAWIDE, the ultrawide resolutions).
bool choiceExperimental(const char *key, int value);

enum class Renderer
{
    OpenGL,
    Vulkan
};
const char *rendererKeyValue(Renderer r); // "opengl" / "vulkan"
// What the game program has: ps2EntryRunner.renderers beside it (mok_renderers.h). launcher_renderers.cpp
unsigned builtRenderers(const fs::path &runnerExe);

struct GameSettings
{
    std::vector<int> values; // parallel to displayOptions()
    Renderer renderer = Renderer::OpenGL;   // the wish in the file; used() is what the game does with it
    unsigned built = mokrenderer::kBoth;    // not from the file: builtRenderers()
    ctl::State controls;                    // controls.* lines
    mokaddon::State addons;                 // addon.* lines; only setAddons changes them
    int preset;                             // graphics.preset (mok_presets.h)
    mokpreset::Memory presetMemory;
    std::vector<std::string> controlWarnings; // what loading the controls.* lines skipped (as the game logs)

    GameSettings();
    void loadFrom(const IniFile &file); // missing keys take the defaults; values are clamped as the game does
    // Keeps every other line of the file. The controls.* block is rewritten at the end of the file
    // exactly as mokctl::save does.
    void storeTo(IniFile &ini) const;
    int wanted() const { return renderer == Renderer::Vulkan ? mokrenderer::kVulkan : mokrenderer::kD3D11; }
    Renderer used() const { return mokrenderer::effective(wanted(), built) == mokrenderer::kVulkan ? Renderer::Vulkan : Renderer::OpenGL; }
    int get(const char *key) const; // the value that counts in the game: without an add-on, the original one
    void set(const char *key, int v); // by hand: one of the preset's settings makes it Custom
    void choosePreset(int preset, mokpreset::Pc pc); // pc: queryPc's answer, and above60 = Vulkan draws; what the settings add to it is filled in here
    mokpreset::Pc withSettings(mokpreset::Pc pc) const;
    // The game's RESET TO DEFAULTS of one page (kGraphicsPage: HDR too).
    void resetPage(int gamePage);
};

// Turns the one ray tracing setting of earlier versions into the three; nothing to do in a newer file.
void updateRayTracing(IniFile &ini);
// Why ray tracing cannot be switched on, or "" when it can. gpuKnown: the check of the graphics card is done;
// gpuReason: what the card or its driver lacks ("" = nothing).
std::string rayTracingBlocked(const GameSettings &s, bool gpuKnown, const std::string &gpuReason);
// With any of the three on: what else has to change before it shows, or "" when nothing.
std::string rayTracingNote(const GameSettings &s);

// The same two for graphics.frame_generation.
std::string frameGenerationBlocked(const GameSettings &s, bool gpuKnown, const std::string &gpuReason);
std::string frameGenerationNote(const GameSettings &s);

constexpr const char *kPcSettingsHeader =
    "# Mark of Kri PC port settings (changed from PC SETTINGS in the game's Options menu)";
bool loadGameSettings(const fs::path &file, GameSettings &out, IniFile &ini);
bool saveGameSettings(const fs::path &file, const GameSettings &s, IniFile &ini);

// Every setting back to its default (display, graphics, HDR, renderer, controls). The previous file
// is copied to <file>.bak first; lines the launcher does not know are kept.
bool resetPcSettings(const fs::path &file, std::string &message, unsigned built = mokrenderer::kBoth);

// Add-ons (mok_addons.h, launcher_addons.cpp). A list is "all", "none" or ids and "preset" (the usual choice for a new
// install) with commas.
bool addonsFromList(const std::string &list, mokaddon::State &out, std::string &error);
// Writes the choice to pc_settings.ini, which need not exist yet. For a new file: first is the renderer to begin with
// (kProcessor: the build's default); add-ons that need Vulkan ask for it where it is built.
bool setAddons(const fs::path &file, const mokaddon::State &wanted, std::string &message, unsigned built = mokrenderer::kBoth,
               int first = mokrenderer::kProcessor);
bool writeAddonList(const fs::path &file); // for installer/build_installer.py
int runAddonSelfTest(const fs::path &dir, std::string &log);

// ---------------------------------------------------------------------------------------------
// launcher.ini (next to the launcher): where the game is and which disc image to use.
// ---------------------------------------------------------------------------------------------
struct LauncherConfig
{
    fs::path runnerExe; // ps2EntryRunner.exe
    fs::path gameDir;   // working directory of the game: holds original/SCUS_971.40, pc_settings.ini, mc0/mc1
    fs::path isoPath;   // the user's Mark of Kri disc image
    bool keepOpen = false; // come back to the launcher after the game closes
    fs::path elfPath;      // executable set up from the disc; empty = <gameDir>/original/SCUS_971.40
    std::string cards;         // the graphics cards at the last start, to notice another one
    bool menuSounds = true;    // the game's menu sounds in the launcher; only written when changed
    bool checkUpdates = false; // ask GitHub for new releases when the launcher starts (opt-in)

    void setDefaults(const fs::path &launcherDir);
    bool load(const fs::path &file, const fs::path &launcherDir);
    bool save(const fs::path &file) const;
    fs::path pcSettingsPath() const { return gameDir / "pc_settings.ini"; }
    fs::path modsDir() const { return gameDir / "mods"; }
    fs::path elfFile() const;
    // First argument of the game: relative (kElfArgument) while the executable is at its usual place.
    fs::path elfArgument() const;
};
// The folder whose launcher.ini is used: the launcher's own, or when that has neither launcher.ini nor the game,
// the nearest parent folder with one (byog.py writes it in the source folder; the build puts the launcher below it).
fs::path findLauncherRoot(const fs::path &launcherDir);
constexpr const char *kElfArgument = "original/SCUS_971.40"; // first argument the game is started with

// ---------------------------------------------------------------------------------------------
// Shader preparation stamp. Shaders are prepared again when the game exe, its version.txt, the
// renderer or the graphics driver changed since the last successful preparation.
// ---------------------------------------------------------------------------------------------
std::string fileFingerprint(const fs::path &file); // size + hash of the first and last 4 MiB; "" if missing
std::string computeStamp(const fs::path &runnerExe, Renderer renderer, const std::string &gpuId);
std::string readStampFile(const fs::path &file);
bool writeStampFile(const fs::path &file, const std::string &stamp);

// Parses the runner's PS2X_GFX_SELFCHECK output. Returns 1 all compiled, 0 failure reported, -1 no verdict.
int parseSelfCheckOutput(const std::string &text);

// Command line for the game: "<exe>" "<elf, usually original/SCUS_971.40>" "<iso>".
std::wstring buildGameCommandLine(const fs::path &runnerExe, const fs::path &isoPath, const fs::path &elfArgument = kElfArgument);

// --selftest: runs in <dir> (created if needed). Returns 0 when every check passes.
int runSelfTest(const fs::path &dir, const fs::path &fakeRunner, std::string &log);
// Settings and controls part of the self-test (launcher_selftest_settings.cpp).
int runSettingsSelfTest(const fs::path &dir, std::string &log);
// Disc check, mod list and update check part (launcher_selftest_extra.cpp).
int runFeatureSelfTest(const fs::path &dir, std::string &log);
} // namespace mokl
