// Mark of Kri launcher: settings files, shader-preparation stamp and self-test.
#include "launcher_core.h"
#include "launcher_crash.h"
#include "launcher_renderers.h"
#include "launcher_sys.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>

namespace mokl
{
std::string toUtf8(const fs::path &p)
{
    const std::u8string s = p.u8string();
    return std::string(reinterpret_cast<const char *>(s.data()), s.size());
}
fs::path fromUtf8(const std::string &s)
{
    return fs::path(std::u8string(reinterpret_cast<const char8_t *>(s.data()), s.size()));
}

namespace
{
std::string trim(const std::string &s)
{
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
        ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
        --b;
    return s.substr(a, b - a);
}
// Key of a "key=value" line, or "" for comments / other lines.
std::string lineKey(const std::string &line)
{
    if (line.empty() || line[0] == '#' || line[0] == ';')
        return {};
    const size_t eq = line.find('=');
    if (eq == std::string::npos)
        return {};
    return trim(line.substr(0, eq));
}
} // namespace

// ---------------------------------------------------------------------------------------------
bool IniFile::load(const fs::path &file)
{
    m_lines.clear();
    std::ifstream in(file, std::ios::binary);
    if (!in)
        return false;
    std::string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        m_lines.push_back(line);
    }
    // A UTF-8 byte order mark would hide the first key from the game's parser; drop it.
    if (!m_lines.empty() && m_lines[0].rfind("\xEF\xBB\xBF", 0) == 0)
        m_lines[0].erase(0, 3);
    return true;
}

bool IniFile::save(const fs::path &file) const
{
    std::error_code ec;
    if (file.has_parent_path())
        fs::create_directories(file.parent_path(), ec);
    // Write a temporary file and swap it in, so a crash never leaves half a settings file.
    fs::path tmp = file;
    tmp += L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out)
            return false;
        for (const std::string &l : m_lines)
            out << l << "\r\n"; // as the game: it writes in Windows text mode
        if (!out)
            return false;
    }
    fs::rename(tmp, file, ec);
    if (ec)
    {
        fs::remove(file, ec);
        ec.clear();
        fs::rename(tmp, file, ec);
    }
    return !ec;
}

std::optional<std::string> IniFile::get(const std::string &key) const
{
    // The last line wins, as in the game's loader.
    for (auto it = m_lines.rbegin(); it != m_lines.rend(); ++it)
        if (lineKey(*it) == key)
            return trim(it->substr(it->find('=') + 1));
    return std::nullopt;
}

void IniFile::set(const std::string &key, const std::string &value)
{
    bool found = false;
    for (std::string &l : m_lines)
        if (lineKey(l) == key)
        {
            l = key + "=" + value;
            found = true;
        }
    if (!found)
        m_lines.push_back(key + "=" + value);
}

void IniFile::remove(const std::string &key)
{
    m_lines.erase(std::remove_if(m_lines.begin(), m_lines.end(), [&](const std::string &l) { return lineKey(l) == key; }), m_lines.end());
}

// ---------------------------------------------------------------------------------------------
const std::vector<DisplayOption> &displayOptions()
{
    // A null choice is a value that is no longer used: read as the next one, not offered.
    // Every key of kKeys in mok_pc_settings.cpp. Labels are the game's row labels; choices are
    // the values its rows show (index = stored value); defaults are kKeys' and the clamp range is
    // 0..choices-1, as loadSettings() does. Order = the order of the game's pages.
    using T = SettingTab;
#define RT_NEEDS "It knows only what is on the screen. Needs the Vulkan renderer, a graphics card with ray tracing, render " \
                 "resolution 2x or more, and a frame rate of 30 or 60 or frame generation."
    static const std::vector<DisplayOption> opts = {
        // ---- DISPLAY page ----
        {"display.window_mode", "Window mode", 0, {"Windowed", "Borderless fullscreen", "Fullscreen"},
         "Play in a window or fill the whole screen.", T::Display, false, kDisplayPage},
        {"display.resolution", "Resolution", 0,
         {"1280 x 720", "1600 x 900", "1920 x 1080", "2560 x 1440", "3840 x 2160", "960 x 720", "1440 x 1080",
          "2560 x 1080 (ultrawide, experimental)", "3440 x 1440 (ultrawide, experimental)",
          "5120 x 1440 (ultrawide, experimental)"},
         "Size of the game window, or the full screen display mode. Borderless fullscreen uses the desktop "
         "resolution of the monitor.",
         T::Display, false, kDisplayPage},
        {"display.aspect", "Aspect ratio", 0, {"16:9 widescreen", "4:3 original", "Ultrawide (experimental)"},
         "16:9 shows a wider view; 4:3 is the original picture. Ultrawide (experimental, untested) fills a 21:9 or "
         "32:9 window.",
         T::Display, false, kDisplayPage},
        {"display.vsync", "VSync", 1, {"Off", "On"}, "Match the monitor refresh to stop screen tearing.", T::Display,
         false, kDisplayPage},
        {"display.monitor", "Monitor", 0, {"1", "2", "3", "4", "5", "6", "7", "8"},
         "Choose the screen to play on (the game uses the last monitor if this one is not connected).", T::Display,
         false, kDisplayPage},
        {"display.movies", "Movies", 0, {"Full screen", "Original 4:3"},
         "Full screen fills the wide screen (as PCSX2 widescreen shows them); original 4:3 keeps their shape.",
         T::Display, false, kDisplayPage},
        {"display.hud", "Menus and HUD", 0, {"Wide", "Original shape"},
         "In widescreen, wide stretches text and icons across the picture (as PCSX2 widescreen shows them); original shape keeps them "
         "as they were on a 4:3 screen, in the middle.",
         T::Display, false, kDisplayPage},
        {"fps_counter", "FPS counter", 0, {"Off", "FPS", "Details"},
         "Shows the game's own frame rate in the top right corner. Details adds the frame time, vblanks per second and "
         "game speed.",
         T::Display, false, kDisplayPage},
        // ---- GRAPHICS page ----
        {"display.filter", "Upscaling", 0, {"Smooth", "Sharp pixels", "High quality"},
         "How the picture is enlarged: smooth (bilinear, as PCSX2), sharp pixels, or high quality (bicubic, the "
         "cleanest).",
         T::Graphics, false, kGraphicsPage},
        {"graphics.render_res", "Render resolution", 0,
         {"Native (512 x 448, as on PS2)", "2x (1024 x 896)", "3x (1536 x 1344)", "4x (2048 x 1792)", "5x (2560 x 2240, untested)", "6x (3072 x 2688, untested)", "8x (4096 x 3584, untested)"},
         "Draws the 3D world with more pixels. Needs the GPU renderer (a Direct3D 11 graphics card); the game "
         "offers up to 3x on integrated or small GPUs. 5x to 8x are for the fastest cards and have not been tested on many PCs.",
         T::Graphics, false, kGraphicsPage},
        {"graphics.auto_res", "Automatic resolution", 1, {"Off", "On"},
         "Keeps the game smooth: a render resolution of 3x or more (or SSAA 9x, 16x) goes lower while the graphics card "
         "falls behind, and back up afterwards. Off always draws at the chosen resolution.",
         T::Graphics, false, kGraphicsPage},
        {"graphics.aa", "Anti-aliasing", 0, {"Off", nullptr, "SMAA", "SSAA 4x", "SSAA 9x", "SSAA 16x"},
         "Smooths jagged edges. SMAA: sharp, clean edges at little cost. SSAA 4x/9x/16x supersample every pixel "
         "(smoothest, slowest; needs the GPU renderer, 16x needs a faster GPU).",
         T::Graphics, false, kGraphicsPage},
        {"graphics.sharpen", "Sharpening", 0, {"Off", "Low", "Medium", "High"},
         "Brings out texture detail without harsh outlines (contrast-adaptive sharpening).", T::Graphics, false, kGraphicsPage},
        {"graphics.aniso", "Texture filtering", 0, {"Standard", "AF 2x", "AF 4x", "AF 8x", "AF 16x"},
         "Sharper textures on floors and walls seen at an angle (draws at 2x or more). Needs the GPU renderer.",
         T::Graphics, false, kGraphicsPage},
        {"graphics.frame_rate", "Frame rate", 1,
         {"30 fps", "60 fps", "90 fps", "120 fps", "144 fps", "240 fps", "Unlocked (as the display)"},
         "60 is the full speed of the original. 30 is for slow PCs. "
         "menus stay at 30 as on PS2. Above 60 the game still runs at 60 and in-between pictures are added: needs the "
         "Vulkan renderer, render resolution 2x or more, a display that fast and a strong graphics card.",
         T::Graphics, false, kGraphicsPage},
        {"graphics.frame_generation", "Frame generation (FSR, experimental)", 0, {"Off", "On"},
         "Shows 120 pictures a second from the game's 60: the graphics card makes one between every two (AMD FSR 3). Takes the "
         "place of frame rates above 60 and costs far less. Adds about 17 ms of delay; moving things can show double "
         "edges, so the frame rate setting 120 is cleaner where the PC keeps up. Needs the Vulkan renderer, render resolution 2x or more and a display of 120 Hz or more.",
         T::Graphics, false, kGraphicsPage},
        {"graphics.rt_occlusion", "Ray traced shading", 0, {"Off", "On"},
         "Experimental. Soft shading where things meet: under feet, in corners, behind objects. " RT_NEEDS, T::Graphics, true, kGraphicsPage},
        {"graphics.rt_shadows", "Ray traced shadows", 0, {"Off", "On"},
         "Experimental. Ray traced shadows take the place of the characters' own. " RT_NEEDS, T::Graphics, true, kGraphicsPage},
        {"graphics.rt_reflections", "Ray traced reflections", 0, {"Off", "On"},
         "Experimental. Water mirrors what stands around it. " RT_NEEDS, T::Graphics, true, kGraphicsPage},
#undef RT_NEEDS
        // ---- GRAPHICS page, HDR rows ----
        {"graphics.hdr", "HDR", 0, {"Off", "On"},
         "Brighter highlights on an HDR monitor. Needs Use HDR turned on in Windows display settings.", T::Hdr, false,
         kGraphicsPage},
        {"graphics.hdr_peak", "Peak brightness", 0,
         {"Auto", "400 nits", "600 nits", "800 nits", "1000 nits", "1500 nits", "2000 nits", "4000 nits"},
         "Brightest lights and fire. Auto uses what the monitor reports.", T::Hdr, false, kGraphicsPage},
        {"graphics.hdr_paper", "Paper white", 0,
         {"Auto", "80 nits", "100 nits", "150 nits", "200 nits", "250 nits", "300 nits", "400 nits"},
         "Brightness of normal white. Auto follows the Windows SDR content brightness.", T::Hdr, false, kGraphicsPage},
        {"graphics.hdr_gamma", "HDR gamma", 0, {"sRGB", "2.2"},
         "sRGB matches how Windows shows SDR games with HDR on; 2.2 gives deeper shadows (CRT-like).", T::Hdr, false,
         kGraphicsPage},
        // ---- AUDIO page ----
        {"audio.master", "Master volume", 10, {"Off", "10", "20", "30", "40", "50", "60", "70", "80", "90", "100"},
         "Everything you hear; 100 is as loud as the original. The game's own Options menu has the volumes of music and sound.",
         T::Audio, false, kAudioPage},
        {"audio.movies", "Movie volume", 10, {"Off", "10", "20", "30", "40", "50", "60", "70", "80", "90", "100"},
         "Only while a movie plays, on top of the master volume.", T::Audio, false, kAudioPage},
        {"audio.background", "In background", 1, {"Silent", "Play on"}, "The sound while another window is in front of the game.",
         T::Audio, false, kAudioPage},
    };
    return opts;
}

static int usableValue(const DisplayOption &o, int v)
{
    v = std::clamp(v, 0, static_cast<int>(o.choices.size()) - 1);
    return o.choices[static_cast<size_t>(v)] ? v : v + 1; // the last choice is never null
}

int optionIndexOf(const char *key)
{
    const auto &opts = displayOptions();
    for (size_t i = 0; i < opts.size(); ++i)
        if (std::strcmp(opts[i].key, key) == 0)
            return static_cast<int>(i);
    return -1;
}

bool isRayTracing(const std::string &key)
{
    return std::any_of(std::begin(mokaddon::kRayTracing), std::end(mokaddon::kRayTracing), [&](const char *k) { return key == k; });
}

// graphics.ray_tracing of earlier versions becomes the three settings, as the game does it (mok_addons.h).
void updateRayTracing(IniFile &ini)
{
    const auto old = ini.get(mokaddon::kOldRayTracing);
    if (!old)
        return;
    if (std::none_of(std::begin(mokaddon::kRayTracing), std::end(mokaddon::kRayTracing), [&](const char *k) { return ini.get(k).has_value(); }))
        for (int i = 0; i < 3; ++i)
            ini.set(mokaddon::kRayTracing[i], std::to_string(mokaddon::fromOldRayTracing(std::atoi(old->c_str()), i)));
    ini.remove(mokaddon::kOldRayTracing);
}

bool choiceExperimental(const char *key, int value)
{
    if (std::strcmp(key, "display.aspect") == 0)
        return value == 2;
    if (std::strcmp(key, "display.resolution") == 0)
        return value >= 7;
    return false;
}

const char *rendererKeyValue(Renderer r) { return r == Renderer::Vulkan ? "vulkan" : "opengl"; }

namespace
{
mokpreset::Settings presetSettings(const GameSettings &s)
{
    mokpreset::Settings p{};
    for (size_t i = 0; i < p.size(); ++i)
        p[i] = s.get(mokpreset::kKeys[i]);
    return p;
}
} // namespace

GameSettings::GameSettings()
{
    for (const DisplayOption &o : displayOptions())
        values.push_back(o.def);
    preset = mokpreset::find(presetSettings(*this), addons);
}

void GameSettings::loadFrom(const IniFile &file)
{
    IniFile ini = file;
    updateRayTracing(ini);
    const auto &opts = displayOptions();
    for (size_t i = 0; i < opts.size(); ++i)
    {
        int v = opts[i].def;
        if (auto s = ini.get(opts[i].key))
            v = std::atoi(s->c_str()); // as the game reads it
        values[i] = usableValue(opts[i], v);
    }
    renderer = Renderer::OpenGL;
    if (auto r = ini.get("renderer"))
    {
        if (mokrenderer::find(*r) == mokrenderer::kVulkan)
            renderer = Renderer::Vulkan;
    }
    addons = mokaddon::State();
    for (const std::string &l : ini.lines())
        if (const std::string k = lineKey(l); !k.empty())
            addons.readLine(k, l.substr(l.find('=') + 1));
    presetMemory = mokpreset::Memory();
    const auto line = ini.get(mokpreset::kPresetKey);
    preset = mokpreset::ofFile(line.has_value(), line ? std::atoi(line->c_str()) : 0, presetSettings(*this), addons);
    controlWarnings.clear();
    controls = ctl::loadControls(ini, &controlWarnings);
}

void GameSettings::storeTo(IniFile &ini) const
{
    const auto &opts = displayOptions();
    if (ini.lines().empty())
        ini.lines().push_back(kPcSettingsHeader);
    ini.remove(mokaddon::kOldRayTracing);
    for (size_t i = 0; i < opts.size(); ++i)
        ini.set(opts[i].key, std::to_string(values[i]));
    ini.set(mokpreset::kPresetKey, std::to_string(preset));
    // The line stays as it is while it means the same: it may name a renderer of a later version.
    const auto line = ini.get("renderer");
    if (!line || (mokrenderer::find(*line) == mokrenderer::kVulkan) != (renderer == Renderer::Vulkan))
        ini.set("renderer", rendererKeyValue(renderer));
    ctl::storeControls(ini, controls);
}

int GameSettings::get(const char *key) const
{
    const int i = optionIndexOf(key);
    return i < 0 ? 0 : addons.value(key, values[static_cast<size_t>(i)]);
}

void GameSettings::set(const char *key, int v)
{
    const int i = optionIndexOf(key);
    if (i < 0)
        return;
    values[static_cast<size_t>(i)] = usableValue(displayOptions()[static_cast<size_t>(i)], v);
    if (mokpreset::breaks(preset, key))
        preset = mokpreset::kCustom;
}

mokpreset::Pc GameSettings::withSettings(mokpreset::Pc pc) const
{
    pc.above60 = pc.above60 && addons.on("high_fps");
    pc.rateTaken = get("graphics.frame_generation") != 0;
    for (const char *k : mokaddon::kRayTracing)
        pc.rateTaken = pc.rateTaken || get(k) != 0;
    return pc;
}

void GameSettings::choosePreset(int wanted, mokpreset::Pc pc)
{
    mokpreset::Settings s = presetSettings(*this);
    mokpreset::choose(wanted, preset, s, presetMemory, withSettings(std::move(pc)));
    for (size_t i = 0; i < s.size(); ++i)
        if (const int v = addons.value(mokpreset::kKeys[i], s[i]); v != get(mokpreset::kKeys[i])) // a hidden value stays the player's
            values[static_cast<size_t>(optionIndexOf(mokpreset::kKeys[i]))] = v;
}

void GameSettings::resetPage(int gamePage)
{
    const auto &opts = displayOptions();
    for (size_t i = 0; i < opts.size(); ++i)
        if (opts[i].gamePage == gamePage)
            values[i] = opts[i].def;
    if (gamePage == kGraphicsPage)
        preset = mokpreset::find(presetSettings(*this), addons);
}

namespace
{
const char *needsVulkan(const GameSettings &s)
{
    return (s.built & mokrenderer::bit(mokrenderer::kVulkan)) ? "Needs the Vulkan renderer (Advanced tab)."
                                                              : "Needs the Vulkan renderer, which is not installed (Advanced tab).";
}
} // namespace

std::string rayTracingBlocked(const GameSettings &s, bool gpuKnown, const std::string &gpuReason)
{
    if (s.used() != Renderer::Vulkan)
        return needsVulkan(s);
    if (!gpuKnown)
        return "Checking the graphics card...";
    return gpuReason;
}

std::string rayTracingNote(const GameSettings &s)
{
    // Frame generation draws 60 real pictures, whatever higher rate is chosen.
    if (s.get("graphics.frame_rate") > 1 && s.get("graphics.frame_generation") == 0)
        return "No effect above 60 fps: set the frame rate to 30 or 60, or use frame generation.";
    // SSAA and texture filtering also draw at 2x or more.
    if (s.get("graphics.render_res") == 0 && s.get("graphics.aa") < 3 && s.get("graphics.aniso") == 0)
        return "No effect at native resolution: set the render resolution to 2x or more.";
    return "";
}

std::string frameGenerationBlocked(const GameSettings &s, bool gpuKnown, const std::string &gpuReason)
{
    if (s.used() != Renderer::Vulkan)
        return needsVulkan(s);
    if (!gpuKnown)
        return "Checking the graphics card...";
    return gpuReason;
}

std::string frameGenerationNote(const GameSettings &s)
{
    if (s.get("graphics.frame_rate") == 0)
        return "No effect at 30 fps: set the frame rate to 60.";
    // SSAA and texture filtering also draw at 2x or more.
    if (s.get("graphics.render_res") == 0 && s.get("graphics.aa") < 3 && s.get("graphics.aniso") == 0)
        return "No effect at native resolution: set the render resolution to 2x or more.";
    if (s.get("graphics.frame_rate") > 1)
        return "Replaces the chosen frame rate: 60 real and 60 generated pictures a second.";
    return "";
}

bool loadGameSettings(const fs::path &file, GameSettings &out, IniFile &ini)
{
    const bool ok = ini.load(file);
    out.loadFrom(ini);
    return ok;
}

bool saveGameSettings(const fs::path &file, const GameSettings &s, IniFile &ini)
{
    // Re-read first so lines the game wrote since the launcher opened are kept.
    IniFile fresh;
    if (fresh.load(file))
        ini = fresh;
    s.storeTo(ini);
    return ini.save(file);
}

bool resetPcSettings(const fs::path &file, std::string &message, unsigned built)
{
    std::error_code ec;
    IniFile ini;
    const bool existed = fs::exists(file, ec);
    fs::path backup = file;
    backup += L".bak";
    if (existed)
    {
        // No backup, no reset.
        if (!ini.load(file) || !fs::copy_file(file, backup, fs::copy_options::overwrite_existing, ec) || ec)
        {
            message = "Settings were not reset: could not back up " + toUtf8(file);
            return false;
        }
    }
    ini.set("renderer", mokrenderer::wordOf(mokrenderer::defaultOf(built)));
    GameSettings defaults;
    defaults.renderer = mokrenderer::defaultOf(built) == mokrenderer::kVulkan ? Renderer::Vulkan : Renderer::OpenGL;
    if (!existed)
        ini.lines().insert(ini.lines().begin(), kPcSettingsHeader);
    defaults.storeTo(ini);
    if (!ini.save(file))
    {
        message = "Settings were not reset: could not write " + toUtf8(file);
        return false;
    }
    message = existed ? "All settings are back to their defaults. The old file is " + toUtf8(backup)
                      : "Wrote the default settings to " + toUtf8(file);
    return true;
}

// ---------------------------------------------------------------------------------------------
void LauncherConfig::setDefaults(const fs::path &launcherDir)
{
    runnerExe = launcherDir / "ps2EntryRunner.exe";
    gameDir = launcherDir;
    isoPath.clear();
    keepOpen = false;
    elfPath.clear();
    checkUpdates = false;
    menuSounds = true;
    cards.clear();
}

fs::path findLauncherRoot(const fs::path &launcherDir)
{
    std::error_code ec;
    if (fs::exists(launcherDir / "launcher.ini", ec) || fs::exists(launcherDir / "ps2EntryRunner.exe", ec))
        return launcherDir;
    fs::path dir = launcherDir;
    for (int i = 0; i < 6 && dir.has_relative_path(); ++i)
    {
        dir = dir.parent_path();
        // Another program could have a launcher.ini too: ours names the game program.
        IniFile ini;
        if (ini.load(dir / "launcher.ini") && ini.get("runner_exe"))
            return dir;
    }
    return launcherDir;
}

fs::path LauncherConfig::elfFile() const
{
    return elfPath.empty() ? (gameDir / kElfArgument).lexically_normal() : elfPath;
}

fs::path LauncherConfig::elfArgument() const
{
    return elfFile() == (gameDir / kElfArgument).lexically_normal() ? fs::path(kElfArgument) : elfFile();
}

bool LauncherConfig::load(const fs::path &file, const fs::path &launcherDir)
{
    setDefaults(launcherDir);
    IniFile ini;
    if (!ini.load(file))
        return false;
    auto resolve = [&](const std::string &s) {
        fs::path p = fromUtf8(s);
        return p.is_relative() ? (launcherDir / p).lexically_normal() : p;
    };
    if (auto v = ini.get("runner_exe"); v && !v->empty())
        runnerExe = resolve(*v);
    if (auto v = ini.get("game_dir"); v && !v->empty())
        gameDir = resolve(*v);
    if (auto v = ini.get("iso_path"))
        isoPath = v->empty() ? fs::path() : fromUtf8(*v);
    if (auto v = ini.get("keep_open"))
        keepOpen = std::atoi(v->c_str()) != 0;
    // Relative to the game folder, so the folder can be moved.
    if (auto v = ini.get("elf_path"); v && !v->empty())
    {
        const fs::path p = fromUtf8(*v);
        elfPath = (p.is_relative() ? gameDir / p : p).lexically_normal();
    }
    if (auto v = ini.get("check_updates"))
        checkUpdates = std::atoi(v->c_str()) != 0;
    if (auto v = ini.get("menu_sounds"))
        menuSounds = std::atoi(v->c_str()) != 0;
    cards = ini.get("graphics_cards").value_or("");
    return true;
}

bool LauncherConfig::save(const fs::path &file) const
{
    IniFile ini;
    ini.load(file);
    if (ini.lines().empty())
        ini.lines().push_back("# Mark of Kri launcher settings");
    ini.set("runner_exe", toUtf8(runnerExe));
    ini.set("game_dir", toUtf8(gameDir));
    ini.set("iso_path", toUtf8(isoPath));
    ini.set("keep_open", keepOpen ? "1" : "0");
    ini.set("elf_path", toUtf8(elfArgument()));
    ini.set("check_updates", checkUpdates ? "1" : "0");
    if (!menuSounds || ini.get("menu_sounds"))
        ini.set("menu_sounds", menuSounds ? "1" : "0");
    if (!cards.empty())
        ini.set("graphics_cards", cards);
    return ini.save(file);
}

// ---------------------------------------------------------------------------------------------
namespace
{
uint64_t fnv1a(uint64_t h, const unsigned char *p, size_t n)
{
    for (size_t i = 0; i < n; ++i)
    {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}
std::string hex64(uint64_t v)
{
    char b[17];
    std::snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(v));
    return b;
}
} // namespace

std::string fileFingerprint(const fs::path &file)
{
    std::error_code ec;
    const uint64_t size = fs::file_size(file, ec);
    if (ec)
        return {};
    std::ifstream in(file, std::ios::binary);
    if (!in)
        return {};
    constexpr uint64_t kChunk = 4ull << 20;
    std::vector<unsigned char> buf(static_cast<size_t>(std::min(size, kChunk)));
    uint64_t h = 1469598103934665603ull;
    h = fnv1a(h, reinterpret_cast<const unsigned char *>(&size), sizeof(size));
    in.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(buf.size()));
    h = fnv1a(h, buf.data(), static_cast<size_t>(in.gcount()));
    if (size > kChunk)
    {
        in.clear();
        in.seekg(static_cast<std::streamoff>(size - std::min(size - kChunk, kChunk)));
        in.read(reinterpret_cast<char *>(buf.data()), static_cast<std::streamsize>(buf.size()));
        h = fnv1a(h, buf.data(), static_cast<size_t>(in.gcount()));
    }
    return std::to_string(size) + ":" + hex64(h);
}

std::string computeStamp(const fs::path &runnerExe, Renderer renderer, const std::string &gpuId)
{
    std::string s = "mokl-stamp-1";
    s += "|runner=" + fileFingerprint(runnerExe);
    // A version.txt shipped next to the game exe changes with every release.
    s += "|version=" + fileFingerprint(runnerExe.parent_path() / "version.txt");
    s += std::string("|renderer=") + rendererKeyValue(renderer);
    s += "|gpu=" + gpuId;
    return s;
}

std::string readStampFile(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    std::string line;
    if (!in || !std::getline(in, line))
        return {};
    return trim(line);
}

bool writeStampFile(const fs::path &file, const std::string &stamp)
{
    IniFile f;
    f.lines() = {stamp, "# written by the Mark of Kri launcher after the shaders were prepared; delete to prepare again"};
    return f.save(file);
}

int parseSelfCheckOutput(const std::string &text)
{
    const size_t p = text.rfind("[graphics] self-check:");
    if (p == std::string::npos)
        return -1;
    const size_t e = text.find('\n', p);
    const std::string line = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
    if (line.find("all shaders compiled") != std::string::npos)
        return 1;
    return 0;
}

std::wstring buildGameCommandLine(const fs::path &runnerExe, const fs::path &isoPath, const fs::path &elfArgument)
{
    // Same as the run scripts: "<exe>" "original/SCUS_971.40" "<iso>" (argv[2] = disc image).
    auto quote = [](const std::wstring &s) {
        std::wstring r = L"\"";
        for (wchar_t c : s)
            if (c != L'"')
                r += c;
        // A trailing backslash would escape the closing quote.
        size_t bs = 0;
        for (size_t i = r.size(); i > 1 && r[i - 1] == L'\\'; --i)
            ++bs;
        r.append(bs, L'\\');
        return r + L"\"";
    };
    std::wstring cmd = quote(runnerExe.wstring()) + L" " + quote(elfArgument.wstring());
    if (!isoPath.empty())
        cmd += L" " + quote(isoPath.wstring());
    return cmd;
}

// ---------------------------------------------------------------------------------------------
// Self-test
// ---------------------------------------------------------------------------------------------
namespace
{
struct Checker
{
    std::string &log;
    int failures = 0;
    void check(bool ok, const std::string &what)
    {
        log += (ok ? "PASS  " : "FAIL  ") + what + "\n";
        if (!ok)
            ++failures;
    }
};
bool writeText(const fs::path &p, const std::string &s)
{
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream o(p, std::ios::binary | std::ios::trunc);
    o << s;
    return static_cast<bool>(o);
}
std::string readText(const fs::path &p)
{
    std::ifstream i(p, std::ios::binary);
    std::stringstream ss;
    ss << i.rdbuf();
    std::string s = ss.str();
    std::erase(s, '\r'); // text comparisons below are line based
    return s;
}
} // namespace

int runSelfTest(const fs::path &dir, const fs::path &fakeRunner, std::string &log)
{
    Checker c{log};
    std::error_code ec;
    fs::create_directories(dir, ec);
    log += "Mark of Kri launcher self-test in " + toUtf8(dir) + "\n";

    // 1. pc_settings.ini round trip, in the game's own format.
    const fs::path game = dir / "game";
    const fs::path ini = game / "pc_settings.ini";
    writeText(ini, "\xEF\xBB\xBF# Mark of Kri PC port settings (changed from PC SETTINGS in the game's Options menu)\r\n"
                   "display.window_mode=2\r\n"
                   "display.resolution=99\r\n" // out of range: clamped to the last resolution, as the game does
                   "display.aspect=1\n"        // not shown by the launcher: must be kept
                   "graphics.aa=5\n"
                   "graphics.sharpen=3\n"
                   "graphics.aniso=-4\n" // clamped to 0
                   "fps_counter=9\n"     // clamped to 2 (details)
                   "future.key=abc\n");
    {
        GameSettings s;
        IniFile f;
        c.check(loadGameSettings(ini, s, f), "load pc_settings.ini");
        c.check(s.get("display.window_mode") == 2, "window_mode read as 2");
        c.check(s.get("display.resolution") == 9, "resolution 99 clamped to 9");
        c.check(s.get("graphics.aniso") == 0, "aniso -4 clamped to 0");
        c.check(s.get("fps_counter") == 2, "fps_counter 9 clamped to 2");
        c.check(s.get("display.vsync") == 1, "missing vsync takes default 1");
        c.check(s.renderer == Renderer::OpenGL, "missing renderer means opengl");
        s.set("graphics.aa", 2);
        s.set("graphics.hdr", 1);
        s.set("fps_counter", 1);
        s.set("graphics.frame_rate", 9); // clamped to 6 (unlocked)
        s.renderer = Renderer::Vulkan;
        c.check(saveGameSettings(ini, s, f), "save pc_settings.ini");
    }
    {
        const std::string text = readText(ini);
        c.check(text.rfind("# Mark of Kri PC port settings", 0) == 0, "header comment kept, BOM dropped");
        c.check(text.find("display.aspect=1\n") != std::string::npos, "display.aspect kept");
        c.check(text.find("graphics.sharpen=3\n") != std::string::npos, "graphics.sharpen kept");
        c.check(text.find("future.key=abc\n") != std::string::npos, "unknown key future.key kept");
        c.check(text.find("renderer=vulkan\n") != std::string::npos, "renderer=vulkan written");
        c.check(text.find("graphics.aa=2\n") != std::string::npos, "graphics.aa=2 written as integer");
        c.check(text.find("fps_counter=1\n") != std::string::npos, "fps_counter=1 written");
        c.check(text.find("graphics.frame_rate=6\n") != std::string::npos, "frame_rate clamped to 6");
        c.check(text.find("display.resolution=9\n") != std::string::npos, "resolution written clamped");
        GameSettings s;
        IniFile f;
        loadGameSettings(ini, s, f);
        c.check(s.renderer == Renderer::Vulkan && s.get("graphics.hdr") == 1 && s.get("graphics.aa") == 2,
                "reload gives the saved values");
        // Game rewrites the file (it writes only its own keys): the launcher must cope.
        writeText(ini, "# Mark of Kri PC port settings\ndisplay.window_mode=1\ngraphics.aa=4\n");
        loadGameSettings(ini, s, f);
        c.check(s.renderer == Renderer::OpenGL && s.get("graphics.aa") == 4 && s.get("display.window_mode") == 1,
                "file rewritten by the game reloads (renderer falls back to opengl)");
        c.check(s.get("fps_counter") == 0, "missing fps_counter means off");
    }
    {
        // Brand-new file.
        const fs::path fresh = dir / "fresh" / "pc_settings.ini";
        fs::remove(fresh, ec);
        GameSettings s;
        IniFile f;
        c.check(!loadGameSettings(fresh, s, f), "missing pc_settings.ini reports not found");
        c.check(saveGameSettings(fresh, s, f), "create pc_settings.ini");
        const std::string text = readText(fresh);
        c.check(text.rfind(kPcSettingsHeader, 0) == 0 && text.find("display.vsync=1\n") != std::string::npos &&
                    text.find("renderer=opengl\n") != std::string::npos,
                "new file has header, defaults and renderer=opengl");
    }

    // 1b. Every key, the controls.* lines and the settings reset.
    c.failures += runSettingsSelfTest(dir / "settings", log);

    // 2. launcher.ini round trip with a non-ASCII path.
    {
        const fs::path cfgFile = dir / "launcher.ini";
        fs::remove(cfgFile, ec);
        LauncherConfig a;
        a.setDefaults(dir);
        a.isoPath = dir / fromUtf8("Spiele \xC3\xBC\xE6\xB8\xB8\xE6\x88\xB2") / "Mark of Kri.iso";
        a.keepOpen = true;
        c.check(a.save(cfgFile), "save launcher.ini");
        LauncherConfig b;
        c.check(b.load(cfgFile, dir), "load launcher.ini");
        c.check(b.isoPath == a.isoPath && b.runnerExe == a.runnerExe && b.gameDir == a.gameDir && b.keepOpen,
                "launcher.ini round trip (unicode ISO path)");
        writeText(cfgFile, "runner_exe=bin\\ps2EntryRunner.exe\ngame_dir=.\n");
        b.load(cfgFile, dir);
        c.check(b.runnerExe == (dir / "bin" / "ps2EntryRunner.exe").lexically_normal(),
                "relative runner_exe resolves against the launcher folder");
    }

    // 3. Shader stamp.
    {
        const fs::path exe = game / "dummy_runner.exe";
        writeText(exe, std::string(5u << 20, 'x') + "end"); // > 4 MiB: both chunks used
        const fs::path stampFile = game / "shader_stamp.txt";
        fs::remove(stampFile, ec);
        fs::remove(game / "version.txt", ec);
        const std::string s1 = computeStamp(exe, Renderer::OpenGL, "gpu-a");
        c.check(readStampFile(stampFile).empty(), "no stamp: shaders need preparing");
        c.check(writeStampFile(stampFile, s1) && readStampFile(stampFile) == s1, "stamp written and matches");
        c.check(computeStamp(exe, Renderer::OpenGL, "gpu-a") == s1, "same exe gives the same stamp");
        c.check(computeStamp(exe, Renderer::Vulkan, "gpu-a") != s1, "renderer change needs preparing");
        c.check(computeStamp(exe, Renderer::OpenGL, "gpu-b") != s1, "driver/GPU change needs preparing");
        writeText(game / "version.txt", "0.1.0-alpha\n");
        c.check(computeStamp(exe, Renderer::OpenGL, "gpu-a") != s1, "version.txt change needs preparing");
        fs::remove(game / "version.txt", ec);
        writeText(exe, std::string(5u << 20, 'x') + "enD");
        c.check(computeStamp(exe, Renderer::OpenGL, "gpu-a") != s1, "updated exe needs preparing");
        c.check(fileFingerprint(game / "missing.exe").empty(), "missing exe has no fingerprint");
    }

    // 4. Self-check output parsing (text as printed by mokpc::shaderSelfCheck).
    c.check(parseSelfCheckOutput("[graphics] SMAA ready\n[graphics] self-check: all shaders compiled\n") == 1,
            "parse: all shaders compiled");
    c.check(parseSelfCheckOutput("[graphics] self-check: SOME SHADERS FAILED\n") == 0, "parse: failure");
    c.check(parseSelfCheckOutput("Failed to initialize PS2 runtime\n") == -1, "parse: no verdict");

    // 5. Command line.
    {
        const std::wstring cmd = buildGameCommandLine(L"C:\\Game Dir\\ps2EntryRunner.exe", L"D:\\ISOs\\Mark of Kri.iso");
        c.check(cmd == L"\"C:\\Game Dir\\ps2EntryRunner.exe\" \"original\\SCUS_971.40\" \"D:\\ISOs\\Mark of Kri.iso\"" ||
                    cmd == L"\"C:\\Game Dir\\ps2EntryRunner.exe\" \"original/SCUS_971.40\" \"D:\\ISOs\\Mark of Kri.iso\"",
                "game command line");
    }

    // 6. Processes, with the fake runner (built next to the launcher for tests).
    if (!fakeRunner.empty() && fs::exists(fakeRunner))
    {
        const fs::path iso = game / "Mark of Kri test.iso";
        writeText(iso, "not a real disc");
        {
            ChildProcess p;
            std::string err;
            const bool started = p.start(buildGameCommandLine(fakeRunner, iso), game, {{L"PS2X_GFX_SELFCHECK", L"1"}}, {}, err);
            c.check(started, "start self-check process " + err);
            c.check(started && p.wait(30000), "self-check process ends");
            c.check(parseSelfCheckOutput(p.output()) == 1 && p.exitCode() == 0, "self-check reports all shaders compiled");
        }
        {
            ChildProcess p;
            std::string err;
            p.start(buildGameCommandLine(fakeRunner, iso), game,
                    {{L"PS2X_GFX_SELFCHECK", L"1"}, {L"MOKL_FAKE_FAIL", L"1"}}, {}, err);
            p.wait(30000);
            c.check(parseSelfCheckOutput(p.output()) == 0, "failed self-check detected");
        }
        {
            ChildProcess p;
            std::string err;
            const fs::path logFile = game / "last_run.log";
            fs::remove(game / "fake_args.txt", ec);
            p.start(buildGameCommandLine(fakeRunner, iso), game, {}, logFile, err);
            p.wait(30000);
            const std::string args = readText(game / "fake_args.txt");
            c.check(args.find("argv1=original/SCUS_971.40\n") != std::string::npos ||
                        args.find("argv1=original\\SCUS_971.40\n") != std::string::npos,
                    "play: argv[1] is the ELF path");
            c.check(args.find("argv2=" + toUtf8(iso) + "\n") != std::string::npos, "play: argv[2] is the ISO path");
            c.check(args.find("selfcheck=0\n") != std::string::npos, "play: no self-check variable");
            const std::string cwdLine = "cwd=" + toUtf8(fs::weakly_canonical(game)) + "\n";
            c.check(args.find(cwdLine) != std::string::npos, "play: working directory is the game folder");
            c.check(readText(logFile).find("fake runner") != std::string::npos, "play: output goes to last_run.log");
        }
    }
    else
        log += "SKIP  process tests (fake runner not found: " + toUtf8(fakeRunner) + ")\n";

    // 6b. Disc check, mod list, update check.
    c.failures += runFeatureSelfTest(dir / "features", log);

    // 6d. Add-ons.
    c.failures += runAddonSelfTest(dir / "addons", log);

    // 6e. Renderers.
    c.failures += runRendererSelfTest(dir / "renderers", log);

    // 6c. Crash reports.
    c.failures += runCrashSelfTest(dir / "crash", fakeRunner, log);

    // 7. Vulkan probe (report only: the result depends on the machine).
    {
        const VulkanProbe v = probeVulkan();
        log += std::string("INFO  Vulkan: ") + (v.available ? "available, " + v.deviceName : "not available: " + v.reason) + "\n";
        std::string name;
        log += "INFO  GPU id: " + gpuIdentity(&name) + " (" + name + ")\n";
        const int hdr = windowsHdrState();
        log += std::string("INFO  Windows HDR: ") + (hdr == 1 ? "on" : hdr == 0 ? "off" : "unknown") + "\n";
    }

    log += c.failures == 0 ? "RESULT: all checks passed\n" : "RESULT: " + std::to_string(c.failures) + " check(s) FAILED\n";
    return c.failures == 0 ? 0 : 1;
}
} // namespace mokl
