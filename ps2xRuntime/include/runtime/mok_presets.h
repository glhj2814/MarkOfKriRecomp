#pragma once

// Graphics presets: Automatic, Low, Medium, High, Ultra and Custom. The game (PC SETTINGS > GRAPHICS, mok_pc_settings.cpp)
// and the launcher (Graphics tab) both include this file, so both have the same table and make the same choice for a PC.
//
// graphics.preset in pc_settings.ini is one of Preset. Low to Ultra set the picture (the first kQuality keys below) and
// leave the frame rate alone; Automatic sets the frame rate too and is worked out again at every start, so another graphics
// card or monitor counts. Any of these settings changed by hand makes it Custom. A file without the line, from before the
// presets, keeps its settings: it shows the preset they happen to make, or Custom.
// Never touched: HDR, window, controls, camera, renderer, ray tracing and frame generation.
// Standard library only.

#include "mok_addons.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <string>

namespace mokpreset
{
    enum Preset // stored: never change a number
    {
        kAutomatic,
        kLow,
        kMedium,
        kHigh,
        kUltra,
        kCustom,
        kPresetCount
    };
    inline constexpr char kPresetKey[] = "graphics.preset";
    inline constexpr const char *kNames[kPresetCount] = {"Automatic", "Low", "Medium", "High", "Ultra", "Custom"};

    inline constexpr int kQuality = 6;      // the first six: the picture
    inline constexpr int kRate = kQuality;  // the last one: only Automatic sets it
    inline constexpr const char *kKeys[] = {"graphics.render_res", "graphics.auto_res", "graphics.aa", "graphics.sharpen",
                                            "display.filter", "graphics.aniso", "graphics.frame_rate"};
    inline constexpr int kCount = static_cast<int>(sizeof(kKeys) / sizeof(kKeys[0]));
    using Settings = std::array<int, kCount>;
    inline int indexOfKey(const char *key)
    {
        for (int i = 0; i < kCount; ++i)
            if (std::strcmp(kKeys[i], key) == 0)
                return i;
        return -1;
    }

    // Low: the defaults of the port, the PS2's own resolution. Medium: what the installer's usual choice begins with.
    // Ultra: the settings measured on an RTX 3080 (audits/perf/high_fps_results.md).
    //                                    resolution, automatic, SMAA, sharpen, enlarging, anisotropic
    inline constexpr int kTable[kPresetCount][kQuality] = {
        {},                 // Automatic: decide()
        {0, 1, 0, 0, 0, 0}, // Low: native, no anti-aliasing, smooth, standard
        {1, 1, 2, 0, 2, 3}, // Medium: 2X, SMAA, high quality, 8X
        {2, 1, 2, 0, 2, 4}, // High: 3X, SMAA, high quality, 16X
        {3, 1, 2, 0, 2, 4}, // Ultra: 4X, SMAA, high quality, 16X
        {},                 // Custom: the player's own
    };
    // graphics.frame_rate. 240 (5) and unlocked (6) are experimental and never picked.
    inline constexpr int kRate60 = 1, kRate90 = 2, kRate120 = 3, kRate144 = 4;

    struct Pc
    {
        std::string card;         // as Windows names it; empty: none, or unknown
        uint64_t memory = 0;      // the card's own, bytes
        uint32_t threads = 0;     // of the processor; 0: unknown
        uint32_t width = 0, height = 0, hz = 0; // the monitor the game plays on; 0: unknown
        bool above60 = false;     // the Vulkan renderer is used and the add-on for more than 60 is ticked
        bool rateTaken = false;   // ray tracing or frame generation is on: both start from 60
    };
    // The card and the monitor (display.monitor), from Windows: mok_presets_query.h.
    Pc queryPc(int monitor);

    struct Choice
    {
        int preset = kMedium; // Low to Ultra
        int rate = kRate60;
        std::string reason;       // one sentence for the launcher
        std::string hint0, hint1; // the same for the game's menu: at most 31 of its characters each
    };

    // How strong a card is for this game: 0 weak, 1 unknown, 2 good, 3 as fast as the RTX 3080 or faster.
    // MEASURED: only the RTX 3080. ESTIMATED: every other name, from the usual distance between cards in benchmarks: at least
    // the 3080's speed for 3; for 2 at least about 55 % of it, and 3X draws 56 % of the pixels of 4X. A name that is not here
    // counts as unknown however fast the card may be.
    inline int cardClass(const std::string &name, uint64_t memory)
    {
        std::string s; // "AMD Radeon(TM) RX 6800" -> "AMD RADEON RX 6800"
        for (size_t i = 0; i < name.size(); ++i)
        {
            if (name[i] == '(' && name.find(')', i) != std::string::npos)
                i = name.find(')', i);
            else
                s += static_cast<char>(std::toupper(static_cast<unsigned char>(name[i])));
        }
        const auto has = [&s](const char *text) {
            const size_t at = s.find(text), end = at == std::string::npos ? at : at + std::strlen(text);
            return at != std::string::npos && (end == s.size() || !std::isalnum(static_cast<unsigned char>(s[end])));
        };
        // 3 GB is also where the game itself starts to hide its heaviest settings.
        if (name.empty() || memory < (3ull << 30) || has("RADEON GRAPHICS"))
            return 0;
        int c = 1;
        for (const char *n : {"RTX 5060", "RTX 4070", "RTX 4060", "RTX 3070", "RTX 3060 TI", "RTX 2080", "RX 9060", "RX 7700", "RX 7600",
                              "RX 6800", "RX 6750", "RX 6700"})
            c = has(n) ? 2 : c;
        for (const char *n : {"RTX 5090", "RTX 5080", "RTX 5070", "RTX 4090", "RTX 4080", "RTX 4070 TI", "RTX 4070 SUPER", "RTX 3090",
                              "RTX 3080", "RX 9070", "RX 7900", "RX 7800", "RX 6950", "RX 6900"})
            c = has(n) ? 3 : c;
        if (c > 1 && (has("LAPTOP") || has("MAX-Q") || has("MOBILE"))) // far slower than their names
            --c;
        if (memory < (5ull << 30)) // not measured with little memory
            c = 1;
        else if (memory < (7ull << 30))
            c = std::min(c, 2);
        return c;
    }

    inline Choice decide(const Pc &pc)
    {
        Choice c;
        const int card = cardClass(pc.card, pc.memory);
        const uint32_t lines = std::min(pc.width, pc.height); // a monitor on its side has as many
        // 3X draws 1344 lines: more than a 1080p or 1200p screen shows.
        const bool smallScreen = card == 3 && lines > 0 && lines <= 1200;
        c.preset = card == 0 ? kLow : card == 1 ? kMedium : card == 2 || smallScreen ? kHigh : kUltra;

        // The highest rate for the card that fits the monitor. One that divides its refresh rate comes first, because then every
        // picture stays equally long: 120 on 240 Hz, although 144 was measured to hold as well (119.3 and 142.4 a second).
        // The limit of 120 for class 2 and the 12 threads are estimates: only a 24 thread i9-12900K was measured.
        static constexpr int kHz[] = {30, 60, 90, 120, 144};
        const int most = card == 3 ? kRate144 : card == 2 ? kRate120 : kRate60;
        const bool slowProcessor = pc.threads > 0 && pc.threads < 12;
        const bool open = pc.above60 && !pc.rateTaken && !slowProcessor;
        bool even = false;
        for (int pass = 0; pass < 2 && open && c.rate == kRate60; ++pass)
            for (int r = most; r > kRate60 && c.rate == kRate60; --r)
            {
                const double times = static_cast<double>(pc.hz) / kHz[r]; // 143 and 239 Hz are 144 and 240
                const bool shows = pc.hz + 1u >= static_cast<uint32_t>(kHz[r]);
                even = pass == 0 && std::fabs(times - std::round(times)) < 0.02;
                if (shows && (even || pass == 1))
                    c.rate = r;
            }

        const std::string fps = std::to_string(kHz[c.rate]), hz = std::to_string(pc.hz);
        const std::string picture = card == 0 ? (pc.card.empty() ? "no graphics card was found" : pc.card + " has too little speed or memory for more")
                                    : card == 1 ? "how fast " + pc.card + " runs this game is not known, so this is a careful choice"
                                    : card == 2 ? pc.card + " is a good card for this game"
                                    : smallScreen ? "that already draws more lines than your screen shows"
                                                  : pc.card + " is fast enough for the sharpest picture";
        const std::string rate = c.rate > kRate60 ? (even ? "your " + hz + " Hz screen shows that evenly" : "your " + hz + " Hz screen can show it")
                                 : card < 2       ? "60 is the safe frame rate"
                                 : pc.hz < 89     ? (pc.hz ? "your screen shows no more than " + hz : std::string("how fast your screen is could not be found out"))
                                 : pc.rateTaken   ? "ray tracing and frame generation work from 60"
                                 : !pc.above60    ? "more needs the Vulkan renderer and its add-on"
                                                  : "more needs a faster processor";
        c.reason = std::string(kNames[c.preset]) + " at " + fps + " fps: " + picture + ", and " + rate + ".";
        std::string name = kNames[c.preset];
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
        c.hint0 = "FOR THIS PC: " + name + ", " + fps + " FPS";
        c.hint1 = card == 0 ? "THE GRAPHICS CARD IS WEAK" : card == 1 ? "CAREFUL: CARD NOT KNOWN YET" : smallScreen ? "SHARP ENOUGH FOR YOUR SCREEN" : card == 2 ? "A GOOD GRAPHICS CARD" : "A FAST GRAPHICS CARD";
        if (card >= 2 && c.rate > kRate60 && !smallScreen)
            c.hint1 = std::string(card == 2 ? "A GOOD CARD, " : "A FAST CARD, ") + hz + " HZ SCREEN";
        return c;
    }

    // The settings are the ones that count in the game, so without the add-ons that are not ticked.
    inline bool same(int preset, const Settings &s, const mokaddon::State &addons)
    {
        for (int i = 0; i < kQuality; ++i)
            if (addons.value(kKeys[i], kTable[preset][i]) != s[static_cast<size_t>(i)])
                return false;
        return true;
    }
    inline int find(const Settings &s, const mokaddon::State &addons)
    {
        for (int p = kLow; p <= kUltra; ++p)
            if (same(p, s, addons))
                return p;
        return kCustom;
    }
    // What a settings file has. stored: its graphics.preset; hasLine: it has one.
    inline int ofFile(bool hasLine, int stored, const Settings &s, const mokaddon::State &addons)
    {
        if (!hasLine)
            return find(s, addons);
        return stored == kAutomatic || (stored >= kLow && stored <= kUltra && same(stored, s, addons)) ? stored : kCustom;
    }
    // Whether a change of this setting by hand makes the preset Custom.
    inline bool breaks(int preset, const char *key)
    {
        const int i = indexOfKey(key);
        return i >= 0 && (i < kQuality || preset == kAutomatic);
    }
    // Without the add-ons for the picture there is nothing to choose.
    inline bool shown(const mokaddon::State &addons) { return addons.on("resolution") || addons.on("smoothing") || addons.on("textures"); }

    // What the rows remember while the program runs, so that a look at the presets loses nothing.
    struct Memory
    {
        Settings custom{};
        bool hasCustom = false;
        int rate = -1; // before Automatic
    };
    inline bool customOffered(int preset, const Memory &m) { return preset == kCustom || m.hasCustom; }
    // The player chooses `wanted`, or Automatic is worked out again.
    inline void choose(int wanted, int &preset, Settings &s, Memory &m, const Pc &pc)
    {
        if (preset == kCustom && wanted != kCustom)
        {
            m.custom = s;
            m.hasCustom = true;
        }
        if (preset == kAutomatic && wanted != kAutomatic && m.rate >= 0)
            s[kRate] = m.rate;
        if (preset != kAutomatic && wanted == kAutomatic)
            m.rate = s[kRate];
        if (wanted == kCustom)
        {
            if (m.hasCustom)
                s = m.custom;
        }
        else
        {
            const Choice c = wanted == kAutomatic ? decide(pc) : Choice{};
            std::copy_n(kTable[wanted == kAutomatic ? c.preset : wanted], kQuality, s.begin());
            if (wanted == kAutomatic)
                s[kRate] = c.rate;
        }
        preset = wanted;
    }
}
