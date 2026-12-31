// Mark of Kri launcher: self-test of every pc_settings.ini key, the controls.* text and the reset.
// The expected tables are written out here on purpose (from mok_pc_settings.cpp and mok_controls.cpp
// of 01_controls_backend.patch), so a change to the launcher's own tables shows up.
#include "launcher_core.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

namespace mokl
{
namespace
{
struct Expected
{
    const char *key;
    int def;
    int max; // clamp range 0..max
    int gamePage;
};
const Expected kExpected[] = {
    {"display.window_mode", 0, 2, kDisplayPage}, {"display.resolution", 0, 9, kDisplayPage}, {"display.aspect", 0, 2, kDisplayPage},
    {"display.vsync", 1, 1, kDisplayPage},       {"display.monitor", 0, 7, kDisplayPage},    {"display.movies", 0, 1, kDisplayPage},
    {"fps_counter", 0, 2, kDisplayPage}, {"display.hud", 0, 1, kDisplayPage},
    {"graphics.frame_generation", 0, 1, kGraphicsPage},
    {"display.filter", 0, 2, kGraphicsPage},       {"graphics.render_res", 0, 6, kGraphicsPage}, {"graphics.aa", 0, 5, kGraphicsPage},
    {"graphics.sharpen", 0, 3, kGraphicsPage},     {"graphics.aniso", 0, 4, kGraphicsPage},      {"graphics.frame_rate", 1, 6, kGraphicsPage},
    {"graphics.auto_res", 1, 1, kGraphicsPage},     {"graphics.rt_occlusion", 0, 1, kGraphicsPage},
    {"graphics.rt_shadows", 0, 1, kGraphicsPage},   {"graphics.rt_reflections", 0, 1, kGraphicsPage},
    {"graphics.hdr", 0, 1, kGraphicsPage},         {"graphics.hdr_peak", 0, 7, kGraphicsPage},   {"graphics.hdr_paper", 0, 7, kGraphicsPage},
    {"graphics.hdr_gamma", 0, 1, kGraphicsPage},
    {"audio.master", 10, 10, kAudioPage},  {"audio.movies", 10, 10, kAudioPage}, {"audio.background", 1, 1, kAudioPage},
};

// What mokctl::save writes for untouched controls.
const char *kDefaultControls = "controls.version=2\n"
                               "controls.key.up=UP\ncontrols.key.down=DOWN\ncontrols.key.left=LEFT\n"
                               "controls.key.right=RIGHT\ncontrols.key.cross=X,SPACE\ncontrols.key.circle=C,ESCAPE\n"
                               "controls.key.square=Z,KP_0\ncontrols.key.triangle=V,KP_1\ncontrols.key.l1=Q\n"
                               "controls.key.r1=E\ncontrols.key.l2=LEFT_SHIFT\ncontrols.key.r2=RIGHT_SHIFT\n"
                               "controls.key.l3=F\ncontrols.key.r3=R\ncontrols.key.start=ENTER\n"
                               "controls.key.select=TAB\ncontrols.key.ls_up=W\ncontrols.key.ls_down=S\n"
                               "controls.key.ls_left=A\ncontrols.key.ls_right=D\ncontrols.key.rs_up=I\n"
                               "controls.key.rs_down=K\ncontrols.key.rs_left=J\ncontrols.key.rs_right=L\n"
                               "controls.key.walk=LEFT_CONTROL\n"
                               "controls.pad.up=DPAD_UP\ncontrols.pad.down=DPAD_DOWN\ncontrols.pad.left=DPAD_LEFT\n"
                               "controls.pad.right=DPAD_RIGHT\ncontrols.pad.cross=A\ncontrols.pad.circle=B\n"
                               "controls.pad.square=X\ncontrols.pad.triangle=Y\ncontrols.pad.l1=LB\ncontrols.pad.r1=RB\n"
                               "controls.pad.l2=LT\ncontrols.pad.r2=RT\ncontrols.pad.l3=LS\ncontrols.pad.r3=RS\n"
                               "controls.pad.start=START\ncontrols.pad.select=BACK\ncontrols.pad.ls_up=NONE\n"
                               "controls.pad.ls_down=NONE\ncontrols.pad.ls_left=NONE\ncontrols.pad.ls_right=NONE\n"
                               "controls.pad.rs_up=NONE\ncontrols.pad.rs_down=NONE\ncontrols.pad.rs_left=NONE\n"
                               "controls.pad.rs_right=NONE\ncontrols.pad.walk=NONE\n"
                               "controls.gamepad=-1\ncontrols.pad_labels=0\ncontrols.button_icons=0\ncontrols.deadzone=10\n"
                               "controls.sensitivity=100\ncontrols.invert_left=0\ncontrols.invert_right=0\n"
                               "controls.swap_sticks=0\ncontrols.trigger_threshold=55\ncontrols.walk_tilt=50\n"
                               "controls.background_input=1\ncontrols.rumble=1\ncontrols.modern_camera=0\n"
                               "controls.camera_speed_x=100\ncontrols.camera_speed_y=100\ncontrols.camera_invert=0\n"
                               "controls.mouse_sensitivity=100\ncontrols.mouse_left=1\ncontrols.mouse_right=5\n"
                               "controls.mouse_middle=6\ncontrols.mouse_back=3\ncontrols.mouse_forward=2\n";

struct ExpectedOption
{
    const char *key;
    int def;
    std::vector<int> values;
};
const std::vector<ExpectedOption> &expectedOptions()
{
    static const std::vector<ExpectedOption> v = {
        {"gamepad", -1, {-1, 0, 1, 2, 3}},
        {"pad_labels", 0, {0, 1, 2}},
        {"button_icons", 0, {0, 1, 2, 3}},
        {"deadzone", 10, {0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50}},
        {"sensitivity", 100, {50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 175, 200}},
        {"invert_left", 0, {0, 1, 2, 3}},
        {"invert_right", 0, {0, 1, 2, 3}},
        {"swap_sticks", 0, {0, 1}},
        {"trigger_threshold", 55, {25, 40, 55, 70, 85}},
        {"walk_tilt", 50, {20, 30, 40, 50, 60, 70, 80}},
        {"background_input", 1, {0, 1}},
        {"rumble", 1, {0, 1}},
        {"modern_camera", 0, {0, 1}},
        {"camera_speed_x", 100, {50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 175, 200}},
        {"camera_speed_y", 100, {50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 175, 200}},
        {"camera_invert", 0, {0, 1, 2, 3}},
        {"mouse_sensitivity", 100, {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 120, 140, 160, 180, 200, 250, 300, 400}},
        {"mouse_left", 1, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}},
        {"mouse_right", 5, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}},
        {"mouse_middle", 6, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}},
        {"mouse_back", 3, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}},
        {"mouse_forward", 2, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17}},
    };
    return v;
}

std::string readRaw(const fs::path &p)
{
    std::ifstream i(p, std::ios::binary);
    std::stringstream ss;
    ss << i.rdbuf();
    return ss.str();
}
void writeRaw(const fs::path &p, const std::string &s)
{
    std::ofstream o(p, std::ios::binary | std::ios::trunc);
    o << s;
}
std::string crlf(const std::string &s)
{
    std::string r;
    for (char ch : s)
    {
        if (ch == '\n')
            r += '\r';
        r += ch;
    }
    return r;
}
} // namespace

int runSettingsSelfTest(const fs::path &dir, std::string &log)
{
    int failures = 0, passes = 0;
    auto check = [&](bool ok, const std::string &what) {
        if (ok)
            ++passes;
        else
        {
            ++failures;
            log += "FAIL  " + what + "\n";
        }
    };
    auto section = [&](const std::string &name, int before) {
        log += (failures == before ? "PASS  " : "FAIL  ") + name + "\n";
    };
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path file = dir / "pc_settings.ini";

    // ---- display / graphics / HDR keys ----
    int before = failures;
    const auto &opts = displayOptions();
    check(opts.size() == std::size(kExpected), "number of display/graphics keys");
    for (const Expected &e : kExpected)
    {
        const std::string k = e.key;
        const int i = optionIndexOf(e.key);
        check(i >= 0, k + " present");
        if (i < 0)
            continue;
        check(opts[i].def == e.def, k + " default");
        check(static_cast<int>(opts[i].choices.size()) == e.max + 1, k + " range");
        check(opts[i].gamePage == e.gamePage, k + " reset page");
        check(GameSettings().get(e.key) == e.def, k + " default when missing");
        for (int v = 0; v <= e.max; ++v)
        {
            fs::remove(file, ec);
            GameSettings s, r;
            IniFile f, g;
            s.set(e.key, v);
            const int want = k == "graphics.aa" && v == 1 ? 2 : v; // 1 is no longer used: SMAA
            check(saveGameSettings(file, s, f) && loadGameSettings(file, r, g) && r.get(e.key) == want &&
                      readRaw(file).find(k + "=" + std::to_string(want) + "\r\n") != std::string::npos,
                  k + " round trip " + std::to_string(v));
        }
        for (const auto &[text, want] : {std::pair<const char *, int>{"-7", 0}, {"999", e.max}, {"junk", 0}})
        {
            writeRaw(file, k + "=" + text + "\n");
            GameSettings r;
            IniFile g;
            loadGameSettings(file, r, g);
            check(r.get(e.key) == want, k + " clamps " + text);
        }
        GameSettings s;
        s.set(e.key, e.max);
        for (int page : {kDisplayPage, kGraphicsPage, kAudioPage})
            if (page != e.gamePage)
                s.resetPage(page);
        check(s.get(e.key) == e.max, k + " untouched by the other page's reset");
        s.resetPage(e.gamePage);
        check(s.get(e.key) == e.def, k + " page reset");
    }
    {
        writeRaw(file, "graphics.aa=1\ngraphics.aa=4\n");
        GameSettings r;
        IniFile g;
        loadGameSettings(file, r, g);
        check(r.get("graphics.aa") == 4, "duplicated key: the last line wins, as in the game");
        writeRaw(file, "graphics.aa=1\n");
        loadGameSettings(file, r, g);
        check(r.get("graphics.aa") == 2, "graphics.aa=1 of older versions is read as SMAA");
    }
    section("display, graphics and HDR keys: defaults, round trip of every value, clamping, page reset", before);

    // ---- frame generation: when it can be chosen, and what it says ----
    before = failures;
    {
        GameSettings s;
        check(s.get("graphics.frame_generation") == 0, "frame generation off by default");
        check(frameGenerationBlocked(s, true, "").find("Vulkan renderer") != std::string::npos, "blocked with OpenGL");
        s.renderer = Renderer::Vulkan;
        check(!frameGenerationBlocked(s, false, "").empty(), "blocked while the graphics card is being checked");
        check(frameGenerationBlocked(s, true, "no driver") == "no driver", "blocked with the reason of the graphics card");
        check(frameGenerationBlocked(s, true, "").empty(), "can be chosen with Vulkan");
        check(!frameGenerationNote(s).empty(), "a note at 30 fps");
        s.set("graphics.frame_rate", 1);
        check(!frameGenerationNote(s).empty(), "a note at native resolution");
        s.set("graphics.render_res", 1);
        check(frameGenerationNote(s).empty(), "no note at 60 fps and 2x");
        s.set("graphics.frame_rate", 3);
        check(!frameGenerationNote(s).empty(), "a note above 60 fps");
    }
    section("frame generation: greying and notes", before);

    // ---- ray tracing: when it can be chosen, and what it says ----
    before = failures;
    {
        const char *const rt[] = {"graphics.rt_occlusion", "graphics.rt_shadows", "graphics.rt_reflections"};
        const auto mask = [&](const GameSettings &g) { return g.get(rt[0]) + 2 * g.get(rt[1]) + 4 * g.get(rt[2]); };
        for (const char *k : rt)
        {
            const DisplayOption &o = opts[static_cast<size_t>(optionIndexOf(k))];
            check(std::string(o.label).rfind("Ray traced ", 0) == 0 && std::string(o.help).rfind("Experimental.", 0) == 0 && o.experimental &&
                      o.tab == SettingTab::Graphics && isRayTracing(k),
                  std::string("row ") + k);
        }
        GameSettings s;
        check(mask(s) == 0, "ray tracing off by default");
        for (int m = 0; m < 8; ++m)
        {
            // Over a file with the old setting, whose line has to go.
            writeRaw(file, "graphics.ray_tracing=3\n");
            GameSettings a, b;
            IniFile f, g;
            for (int i = 0; i < 3; ++i)
                a.set(rt[i], m >> i & 1);
            check(saveGameSettings(file, a, f) && loadGameSettings(file, b, g) && mask(b) == m && !g.get("graphics.ray_tracing"),
                  "combination " + std::to_string(m) + " round trip");
        }
        const struct { const char *text; int mask; } old[] = {
            {"graphics.ray_tracing=0\n", 0}, {"graphics.ray_tracing=1\n", 1}, {"graphics.ray_tracing=2\n", 3}, {"graphics.ray_tracing=3\n", 7},
            {"graphics.ray_tracing=9\n", 7}, {"graphics.ray_tracing=-1\n", 0}, {"graphics.ray_tracing=3\ngraphics.rt_shadows=1\n", 2},
            {"graphics.rt_occlusion=0\ngraphics.ray_tracing=3\n", 0}, {"graphics.rt_reflections=1\ngraphics.ray_tracing=0\n", 4}};
        for (const auto &o : old)
        {
            writeRaw(file, o.text);
            GameSettings a, b;
            IniFile f, g;
            check(loadGameSettings(file, a, f) && mask(a) == o.mask, std::string("old setting: ") + o.text);
            check(saveGameSettings(file, a, f) && loadGameSettings(file, b, g) && mask(b) == o.mask && !g.get("graphics.ray_tracing"),
                  std::string("old setting, saved: ") + o.text);
        }
        check(rayTracingBlocked(s, true, "").find("Vulkan renderer") != std::string::npos, "blocked with OpenGL");
        s.renderer = Renderer::Vulkan;
        check(!rayTracingBlocked(s, false, "").empty(), "blocked while the graphics card is being checked");
        check(rayTracingBlocked(s, true, "no ray query") == "no ray query", "blocked with the reason of the graphics card");
        check(rayTracingBlocked(s, true, "").empty(), "can be chosen with Vulkan and ray query");
        s.set(rt[1], 1);
        check(!rayTracingNote(s).empty(), "a note at native resolution");
        s.set("graphics.render_res", 1);
        for (int rate = 0; rate <= 6; ++rate)
            for (int fg = 0; fg <= 1; ++fg)
            {
                s.set("graphics.frame_rate", rate);
                s.set("graphics.frame_generation", fg);
                check(rayTracingNote(s).empty() == (rate <= 1 || fg == 1), "a note above 60 fps without frame generation only: rate " + std::to_string(rate));
            }
        s.addons.set("frame_generation", false);
        check(!rayTracingNote(s).empty(), "frame generation without its add-on does not count");
        s.resetPage(kGraphicsPage);
        check(mask(s) == 0, "page reset switches ray tracing off");
        fs::remove(file, ec);
        writeRaw(file, "graphics.ray_tracing=3\nrenderer=vulkan\n");
        std::string message;
        GameSettings r;
        IniFile g;
        check(resetPcSettings(file, message) && loadGameSettings(file, r, g) && mask(r) == 0 && !g.get("graphics.ray_tracing"),
              "reset of all settings switches ray tracing off");
        fs::remove(file, ec);
        fs::remove(fs::path(file) += L".bak", ec);
    }
    section("ray tracing: 8 combinations, the old setting, blocked with a reason, frame generation, reset", before);

    // ---- graphics presets ----
    before = failures;
    {
        using namespace mokpreset;
        const auto pcOf = [](const char *card, uint64_t gb, uint32_t w, uint32_t h, uint32_t hz, uint32_t threads = 24, bool above60 = true) {
            Pc pc;
            pc.card = card, pc.memory = gb << 30, pc.width = w, pc.height = h, pc.hz = hz, pc.threads = threads, pc.above60 = above60;
            return pc;
        };
        const auto read = [&] {
            GameSettings r;
            IniFile g;
            loadGameSettings(file, r, g);
            return r;
        };
        const auto save = [&](const GameSettings &s) {
            IniFile f;
            return saveGameSettings(file, s, f);
        };
        const Pc ref = pcOf("NVIDIA GeForce RTX 3080", 10, 2560, 1440, 240);
        for (int p = kAutomatic; p <= kUltra; ++p)
        {
            fs::remove(file, ec);
            GameSettings s;
            s.set("graphics.sharpen", 3);
            s.choosePreset(p, ref);
            check(save(s) && read().preset == p && read().values == s.values, std::string("round trip of preset ") + kNames[p]);
            for (int i = 0; i < kCount; ++i) // every covered setting changed by hand
            {
                GameSettings h = s;
                const int v = h.get(kKeys[i]);
                h.set(kKeys[i], v ? v - 1 : 1);
                const bool covered = i < kQuality || p == kAutomatic;
                check(h.preset == (covered ? static_cast<int>(kCustom) : p) && save(h) && read().preset == h.preset,
                      std::string(kNames[p]) + ", then " + kKeys[i] + " by hand");
            }
        }
        // What a preset must leave alone.
        GameSettings all;
        for (const DisplayOption &o : opts)
            all.set(o.key, static_cast<int>(o.choices.size()) - 1);
        for (int p = kAutomatic; p <= kUltra; ++p)
        {
            GameSettings s = all;
            s.choosePreset(p, ref);
            for (size_t i = 0; i < opts.size(); ++i)
                check(indexOfKey(opts[i].key) >= 0 || s.values[i] == all.values[i], std::string(kNames[p]) + " leaves alone " + opts[i].key);
            check(s.renderer == all.renderer && (p == kAutomatic ? s.get("graphics.frame_rate") == kRate60 : s.get("graphics.frame_rate") == all.get("graphics.frame_rate")),
                  std::string(kNames[p]) + ": the frame rate is Automatic's only, 60 with ray tracing on");
            check(s.presetMemory.hasCustom, "own mix remembered");
            s.choosePreset(kCustom, ref);
            check(s.values == all.values, std::string("back from ") + kNames[p] + " to the own mix");
        }
        {
            GameSettings s;
            s.choosePreset(kAutomatic, ref);
            check(s.get("graphics.frame_rate") == kRate120, "Automatic sets the rate");
            s.choosePreset(kLow, ref);
            check(s.get("graphics.frame_rate") == kRate60, "passing through Automatic does not leave its frame rate behind");
        }
        // Files from before the presets.
        const std::string old = "graphics.aa=5\ngraphics.sharpen=3\ngraphics.render_res=3\ngraphics.aniso=4\ngraphics.frame_rate=5\ndisplay.filter=2\n";
        writeRaw(file, old);
        GameSettings o = read();
        check(o.preset == kCustom && o.get("graphics.aa") == 5 && o.get("graphics.frame_rate") == 5 && o.get("graphics.render_res") == 3 && readRaw(file) == old,
              "old file: Custom, nothing changed");
        check(save(o) && read().values == o.values && read().preset == kCustom, "old file, saved: the same settings");
        writeRaw(file, "graphics.aa=2\ngraphics.render_res=3\ngraphics.aniso=4\ndisplay.filter=2\ngraphics.frame_rate=5\n");
        check(read().preset == kUltra && read().get("graphics.frame_rate") == 5, "old file that happens to be Ultra");
        writeRaw(file, "graphics.preset=2\ngraphics.aa=5\n");
        check(read().preset == kCustom && read().get("graphics.aa") == 5, "a file changed by hand is Custom");
        writeRaw(file, "graphics.preset=99\n");
        check(read().preset == kCustom, "a preset there is not");
        // Without add-ons: hidden values stay the player's.
        writeRaw(file, "addon.smoothing=0\naddon.high_fps=0\ngraphics.aa=5\ngraphics.frame_rate=5\n");
        o = read();
        o.choosePreset(kUltra, ref);
        check(save(o) && read().preset == kUltra && readRaw(file).find("graphics.aa=5\r\n") != std::string::npos, "without smooth edges: Ultra, the hidden value stays");
        o.choosePreset(kAutomatic, ref);
        check(o.get("graphics.frame_rate") == kRate60, "without the add-on Automatic stays at 60");
        fs::remove(file, ec);

        // Automatic.
        const struct
        {
            Pc pc;
            int preset, rate;
        } picks[] = {
            {ref, kUltra, kRate120},
            {pcOf("NVIDIA GeForce RTX 3080", 10, 2560, 1440, 144), kUltra, kRate144},
            {pcOf("NVIDIA GeForce RTX 3080", 10, 2560, 1440, 143), kUltra, kRate144},
            {pcOf("NVIDIA GeForce RTX 3080", 10, 2560, 1440, 165), kUltra, kRate144},
            {pcOf("NVIDIA GeForce RTX 3080", 10, 3840, 2160, 60), kUltra, kRate60},
            {pcOf("NVIDIA GeForce RTX 3080", 10, 1920, 1080, 120), kHigh, kRate120},
            {pcOf("NVIDIA GeForce RTX 3080", 10, 2560, 1440, 0), kUltra, kRate60},
            {pcOf("NVIDIA GeForce RTX 3080", 10, 2560, 1440, 240, 8), kUltra, kRate60},
            {pcOf("NVIDIA GeForce RTX 3080", 10, 2560, 1440, 240, 24, false), kUltra, kRate60},
            {pcOf("NVIDIA GeForce RTX 3080 Laptop GPU", 8, 2560, 1440, 240), kHigh, kRate120},
            {pcOf("NVIDIA GeForce RTX 3060", 12, 2560, 1440, 144), kMedium, kRate60},
            {pcOf("NVIDIA GeForce RTX 3060 Ti", 8, 2560, 1440, 144), kHigh, kRate120},
            {pcOf("AMD Radeon(TM) RX 6800M", 12, 2560, 1440, 144), kMedium, kRate60},
            {pcOf("AMD Radeon RX 7900 XTX", 24, 2560, 1440, 100), kUltra, kRate90},
            {pcOf("Some Card 9000", 32, 3840, 2160, 240), kMedium, kRate60},
            {pcOf("Intel(R) UHD Graphics 770", 0, 1920, 1080, 144), kLow, kRate60},
            {pcOf("AMD Radeon(TM) Graphics", 4, 1920, 1080, 144), kLow, kRate60},
            {Pc(), kLow, kRate60},
        };
        for (const auto &t : picks)
        {
            const Choice c = decide(t.pc);
            check(c.preset == t.preset && c.rate == t.rate, "Automatic: " + c.reason);
        }
        // Never above the monitor, never 240 or unlocked, and texts that fit the game's menu.
        const int kHz[] = {30, 60, 90, 120, 144, 240};
        bool capped = true, fits = true;
        for (const char *card : {"NVIDIA GeForce RTX 5090", "NVIDIA GeForce RTX 4060", "Unknown", ""})
            for (uint32_t hz = 0; hz <= 500; ++hz)
                for (uint32_t lines : {1080u, 1440u, 2160u})
                {
                    const Choice c = decide(pcOf(card, 24, lines * 16 / 9, lines, hz));
                    capped = capped && c.rate >= kRate60 && c.rate <= kRate144 && (c.rate == kRate60 || kHz[c.rate] <= static_cast<int>(hz) + 1);
                    fits = fits && c.hint0.size() <= 31 && c.hint1.size() <= 31;
                }
        check(capped, "never above the refresh rate, never 240");
        check(fits, "hints fit the game's menu");
        Pc rt = ref;
        rt.rateTaken = true;
        check(decide(rt).rate == kRate60, "with ray tracing or frame generation: 60");
    }
    section("graphics presets: round trip, by hand, what stays, old files, Automatic, refresh rate", before);

    // ---- controls text ----
    before = failures;
    check(ctl::controlsIniText(ctl::State()) == kDefaultControls, "default controls text");
    {
        fs::remove(file, ec);
        GameSettings s;
        IniFile f;
        saveGameSettings(file, s, f);
        const std::string text = readRaw(file);
        const std::string block = crlf(kDefaultControls);
        check(text.size() >= block.size() && text.compare(text.size() - block.size(), block.size(), block) == 0,
              "saved controls block is byte-identical (CRLF) and last in the file");
    }
    section("controls: default text identical to the game's", before);

    // ---- controls options ----
    before = failures;
    for (int o = 0; o < ctl::kOptCount; ++o)
    {
        const ExpectedOption &e = expectedOptions()[static_cast<size_t>(o)];
        const std::string k = std::string("controls.") + e.key;
        check(std::strcmp(ctl::option(o).ini, e.key) == 0 && ctl::option(o).def == e.def && ctl::option(o).values == e.values,
              k + " definition");
        for (int v : e.values)
        {
            const ctl::State s = ctl::parseControlsText(k + "=" + std::to_string(v) + "\n");
            check(s.opt[o] == v && ctl::controlsIniText(s).find(k + "=" + std::to_string(v) + "\n") != std::string::npos,
                  k + " round trip " + std::to_string(v));
        }
        check(ctl::parseControlsText(k + "=-999\n").opt[o] == e.values.front(), k + " clamps low");
        check(ctl::parseControlsText(k + "=999\n").opt[o] == e.values.back(), k + " clamps high");
    }
    check(ctl::parseControlsText("controls.deadzone=13\n").opt[ctl::kOptDeadzone] == 15, "deadzone snaps to the nearest step");
    check(expectedOptions().size() == static_cast<size_t>(ctl::kOptCount), "number of controls options");
    {
        // The numbers of the mouse button actions are in players' files.
        const char *names[] = {"NONE", "CROSS", "CIRCLE", "SQUARE", "TRIANGLE", "L1", "R1", "L2", "R2", "L3", "R3", "START",
                               "SELECT", "D-PAD UP", "D-PAD DOWN", "D-PAD LEFT", "D-PAD RIGHT", "WALK"};
        for (int o = ctl::kOptMouseLeft; o <= ctl::kOptMouseForward; ++o)
            for (int v = 0; v < static_cast<int>(std::size(names)); ++v)
                check(ctl::optionText(o, v) == names[v], std::string("mouse button action ") + names[v]);
        const std::string old = "controls.version=2\ncontrols.key.cross=T\ncontrols.modern_camera=1\n";
        const ctl::State s = ctl::parseControlsText(old);
        check(s.keys[ctl::kActCross][0] == 'T' && s.opt[ctl::kOptModernCamera] == 1 && s.opt[ctl::kOptMouseLeft] == 1,
              "a file from before the mouse options keeps its keys and gets the mouse defaults");
    }
    check(ctl::parseControlsText("controls.sensitivity=160\n").opt[ctl::kOptSensitivity] == 150, "sensitivity snaps");
    section("controls options: every value, nearest-value clamping", before);

    // ---- bindings ----
    before = failures;
    // Every default binding removed, so that no name below is a duplicate of one.
    std::string unbound;
    for (int a = 0; a < ctl::kActionCount; ++a)
        unbound += std::string("controls.key.") + ctl::action(a).ini + "=NONE\ncontrols.pad." + ctl::action(a).ini + "=NONE\n";
    for (const ctl::KeyName &k : ctl::keyNames())
    {
        const ctl::State s = ctl::parseControlsText(unbound + "controls.key.walk=" + k.ini + "\n");
        check(s.keys[ctl::kActWalk][0] == k.code, std::string("key name ") + k.ini);
        check(ctl::keyFromScancode(ctl::scancodeFromKey(k.code)) == k.code && ctl::scancodeFromKey(k.code) != 0,
              std::string("scancode for ") + k.ini);
    }
    for (int p = 0; p < ctl::kPadInputCount; ++p)
    {
        const ctl::State s = ctl::parseControlsText(unbound + "controls.pad.walk=" + ctl::padName(p).ini + "\n");
        check(s.pad[ctl::kActWalk] == p, std::string("controller name ") + ctl::padName(p).ini);
    }
    check(ctl::scancodeFromMessage(0x1Eu << 16, 0) == 0x1E && ctl::keyFromScancode(0x1E) == 'A', "message lParam: A");
    check(ctl::keyFromScancode(ctl::scancodeFromMessage(0x11Cu << 16, 0)) == 335, "message lParam: keypad enter");
    {
        std::vector<std::string> warnings;
        const ctl::State s = ctl::parseControlsText("controls.version=2\ncontrols.key.walk=nonsense, f\ncontrols.pad.walk=ZZ\n"
                                                    "controls.key.l3=f\ncontrols.pad.r3=a\ncontrols.bogus=1\n",
                                                    &warnings);
        check(s.keys[ctl::kActL3][0] == 'F' && s.keys[ctl::kActWalk][0] == 0, "duplicate key stays on the first input");
        check(s.pad[ctl::kActCross] == ctl::kPadA && s.pad[ctl::kActR3] == ctl::kPadNone,
              "duplicate button stays on the first input");
        check(warnings.size() >= 4, "unknown names are reported");
    }
    {
        using namespace ctl;
        State s;
        // A key taken from an input that keeps another key just moves.
        check(assignKey(s, kActL3, ' ').changed && s.keys[kActL3][0] == ' ' && s.keys[kActCross][0] == 'X' &&
                  s.keys[kActCross][1] == 0,
              "key moves");
        // Menu-needed input with one key left and nothing to give back: refused.
        clearBinding(s, kActR3, true, false);
        check(!assignKey(s, kActR3, 265).changed && s.keys[kActUp][0] == 265 && s.keys[kActR3][0] == 0, "only key refused");
        // With a key to give back: swap.
        check(assignKey(s, kActCross, 265).changed && s.keys[kActCross][0] == 265 && s.keys[kActUp][0] != 0, "key swap");
        s = State();
        check(assignKey(s, kActCross, ' ').changed && s.keys[kActCross][0] == ' ' && s.keys[kActCross][1] == 'X',
              "second key becomes first");
        check(!clearBinding(s, kActCross, true, false).changed, "clearing a menu-needed key is refused");
        check(clearBinding(s, kActL1, true, false).changed && s.keys[kActL1][0] == 0, "clearing a key");
        s = State();
        check(assignPad(s, kActSquare, kPadA, false).changed && s.pad[kActCross] == kPadX && s.pad[kActSquare] == kPadA,
              "controller swap");
        check(!assignPad(s, kActLsUp, kPadX, false).changed && s.pad[kActLsUp] == kPadNone,
              "stick row cannot take a menu-needed button");
        check(assignPad(s, kActLsUp, kPadLS, false).changed && s.pad[kActL3] == kPadNone, "button moves to a stick row");
        check(clearBinding(s, kActCross, false, false).changed && s.pad[kActCross] == kPadA && s.pad[kActSquare] == kPadX,
              "controller clear puts the default back");
        check(padFromXInput(0x1000, 0, 0, 55) == kPadA && padFromXInput(0, 140, 0, 55) == kPadNone &&
                  padFromXInput(0, 141, 0, 55) == kPadLT && padFromXInput(0, 0, 255, 85) == kPadRT &&
                  padFromXInput(0x0400, 0, 0, 55) == kPadGuide && padFromXInput(0, 0, 0, 25) == kPadNone,
              "XInput state to controller input");
        s.defaultsKeys();
        s.defaultsPad();
        s.defaultsOptions();
        check(controlsIniText(s) == kDefaultControls, "controls reset to defaults");
    }
    section("controls bindings: names, scancodes, conflict rules, clear, defaults", before);

    // ---- files from before controls.version=2 ----
    before = failures;
    {
        using namespace ctl;
        const std::string v1 = "controls.version=1\ncontrols.key.up=UP,W\ncontrols.key.down=DOWN,S\n"
                               "controls.key.left=LEFT,A\ncontrols.key.right=RIGHT,D\ncontrols.key.l3=NONE\n"
                               "controls.key.r3=NONE\ncontrols.key.ls_up=NONE\ncontrols.key.walk=NONE\n";
        check(controlsIniText(parseControlsText(v1)) == kDefaultControls, "untouched version 1 file gets the new defaults");
        check(controlsIniText(parseControlsText("")) == kDefaultControls, "no controls lines: defaults");
        State s = parseControlsText(v1 + "controls.key.up=UP,T\ncontrols.key.square=I\ncontrols.key.select=R\n");
        check(s.keys[kActUp] == std::array<int, 2>{265, 'T'} && s.keys[kActDown] == std::array<int, 2>{264, 'S'} &&
                  s.keys[kActLsUp][0] == 0 && s.keys[kActLsDown][0] == 0,
              "changed D-pad keys stay, W/A/S/D stay with them");
        check(s.keys[kActSquare][0] == 'I' && s.keys[kActRsUp][0] == 0 && s.keys[kActRsLeft][0] == 0,
              "right stick stays empty when one of its keys is in use");
        check(s.keys[kActSelect][0] == 'R' && s.keys[kActR3][0] == 0 && s.keys[kActL3][0] == 'F', "only free keys are given");
        const std::string text = controlsIniText(s);
        check(controlsIniText(parseControlsText(text)) == text, "migrated bindings are stable");
        s = parseControlsText("controls.version=2\ncontrols.key.walk=NONE\ncontrols.key.l3=NONE\n");
        check(s.keys[kActWalk][0] == 0 && s.keys[kActL3][0] == 0, "keys cleared in a version 2 file stay cleared");
    }
    section("controls: files from before the stick keys", before);

    // ---- unknown lines and reset ----
    before = failures;
    {
        const std::string original = "# my comment\r\ndisplay.vsync=0\r\nfuture.key=abc\r\nrenderer=vulkan\r\n"
                                     "graphics.hdr=1\r\ncontrols.key.l1=R\r\ncontrols.deadzone=30\r\n";
        writeRaw(file, original);
        fs::path bak = file;
        bak += L".bak";
        fs::remove(bak, ec);
        std::string message;
        check(resetPcSettings(file, message), "reset " + message);
        check(readRaw(bak) == original, ".bak holds the previous file");
        const std::string text = readRaw(file);
        check(text.find("# my comment\r\n") != std::string::npos && text.find("future.key=abc\r\n") != std::string::npos,
              "reset keeps unknown lines");
        GameSettings r;
        IniFile g;
        loadGameSettings(file, r, g);
        check(r.values == GameSettings().values && r.renderer == Renderer::OpenGL &&
                  ctl::controlsIniText(r.controls) == kDefaultControls,
              "reset restores every default");
        r.set("graphics.aa", 3);
        saveGameSettings(file, r, g);
        check(readRaw(file).find("future.key=abc\r\n") != std::string::npos, "later saves keep unknown lines");
        fs::remove(file, ec);
        fs::remove(bak, ec);
        check(resetPcSettings(file, message) && fs::exists(file) && !fs::exists(bak), "reset with no file writes defaults");
        // A backup that cannot be written stops the reset.
        writeRaw(file, original);
        fs::create_directories(bak / "x", ec);
        check(!resetPcSettings(file, message) && readRaw(file) == original, "no backup, no reset");
        fs::remove_all(bak, ec);
    }
    section("unknown lines kept; reset with .bak", before);

    log += "INFO  settings checks: " + std::to_string(passes) + " passed, " + std::to_string(failures) + " failed\n";
    return failures;
}
} // namespace mokl
