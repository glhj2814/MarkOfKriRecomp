// Add-ons: changing the choice in pc_settings.ini, the list for the installer, and their part of the self-test.
// What they are and what each one covers: mok_addons.h, shared with the game.
#include "launcher_core.h"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace mokl
{
bool addonsFromList(const std::string &list, mokaddon::State &out, std::string &error)
{
    out.ticked.fill(list == "all");
    if (list == "all" || list == "none")
        return true;
    for (size_t at = 0; at <= list.size();)
    {
        const size_t end = std::min(list.find(',', at), list.size());
        const std::string id = list.substr(at, end - at);
        at = end + 1;
        if (id == "preset")
        {
            for (const mokaddon::Addon &a : mokaddon::kAddons)
                if (a.preset)
                    out.set(a.id, true);
        }
        else if (mokaddon::indexOf(id.c_str()) >= 0)
            out.set(id.c_str(), true);
        else if (!id.empty())
        {
            error = "There is no add-on called " + id;
            return false;
        }
    }
    return true;
}

bool setAddons(const fs::path &file, const mokaddon::State &wanted, std::string &message, unsigned built, int first)
{
    std::error_code ec;
    const bool existed = fs::exists(file, ec);
    IniFile ini;
    if (existed && !ini.load(file)) // never replace a file that cannot be read
    {
        message = "The add-ons were not changed: could not read " + toUtf8(file);
        return false;
    }
    updateRayTracing(ini);
    GameSettings s;
    s.loadFrom(ini);
    // Add-ons that were ticked at any time: their settings are the player's. The others start with what suits them.
    std::string used = "," + ini.get("addons.used").value_or("") + ",";
    const auto wasUsed = [&](const char *id) { return id[0] && used.find("," + std::string(id) + ",") != std::string::npos; };
    for (const mokaddon::Addon &a : mokaddon::kAddons)
        if (existed && s.addons.on(a.id) && !wasUsed(a.id))
            used += std::string(a.id) + ",";
    if (!existed)
    {
        // Every other setting, and the header line.
        const bool vulkan = wanted.wantsVulkan() && (built & mokrenderer::bit(mokrenderer::kVulkan));
        s.renderer = vulkan || mokrenderer::effective(first, built) == mokrenderer::kVulkan ? Renderer::Vulkan : Renderer::OpenGL;
        s.storeTo(ini);
        ini.set(mokpreset::kPresetKey, std::to_string(mokpreset::kAutomatic)); // worked out at every start
    }
    for (const mokaddon::Setting &set : mokaddon::kSettings)
    {
        // Not used before: the row was hidden, so the value in the file is not one the player chose.
        const bool isNew = wanted.allowed(set) && !wasUsed(set.addon) && !wasUsed(set.other);
        // Of a row that is there without the add-on as well, the player may have chosen the value.
        if (!existed || (isNew && set.first == 0))
            ini.set(set.key, std::to_string(wanted.start(set)));
    }
    for (const mokaddon::Addon &a : mokaddon::kAddons)
        if (wanted.on(a.id) && !wasUsed(a.id))
            used += std::string(a.id) + ",";
    ini.set("addons.used", used.size() > 2 ? used.substr(1, used.size() - 2) : "");
    for (int i = 0; i < mokaddon::kCount; ++i)
        ini.set(std::string("addon.") + mokaddon::kAddons[i].id, wanted.on(mokaddon::kAddons[i].id) ? "1" : "0");
    if (!ini.save(file))
    {
        message = "The add-ons were not changed: could not write " + toUtf8(file);
        return false;
    }
    s.loadFrom(ini);
    s.built = built;
    message = !wanted.wantsVulkan() || s.used() == Renderer::Vulkan ? "The add-ons are saved."
              : (built & mokrenderer::bit(mokrenderer::kVulkan))
                  ? "The add-ons are saved. Some of them need the Vulkan renderer: choose it on the Advanced tab."
                  : "The add-ons are saved. Some of them need the Vulkan renderer, which is not installed: see the Advanced tab.";
    return true;
}

bool writeAddonList(const fs::path &file)
{
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    for (const mokaddon::Addon &a : mokaddon::kAddons)
        out << a.id << '\t' << a.group << '\t' << (a.preset ? 1 : 0) << '\t' << a.needs << '\t' << a.label << '\t' << a.text << '\t' << (a.vulkan ? 1 : 0) << '\n';
    out.close();
    return static_cast<bool>(out);
}

int runAddonSelfTest(const fs::path &dir, std::string &log)
{
    int failures = 0;
    const auto check = [&](bool ok, const std::string &what) {
        log += (ok ? "PASS  " : "FAIL  ") + what + "\n";
        failures += ok ? 0 : 1;
    };
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path file = dir / "pc_settings.ini";
    std::string message;
    const auto load = [&] {
        IniFile ini;
        GameSettings s;
        loadGameSettings(file, s, ini);
        return s;
    };
    const auto write = [&](const char *text) { std::ofstream(file, std::ios::binary | std::ios::trunc) << text; };
    const auto line = [&](const char *key) {
        IniFile ini;
        ini.load(file);
        return ini.get(key).value_or("(none)");
    };
    const auto apply = [&](const char *list) {
        mokaddon::State w;
        return addonsFromList(list, w, message) && setAddons(file, w, message);
    };

    // The table itself.
    bool table = true;
    for (const mokaddon::Addon &a : mokaddon::kAddons)
    {
        table = table && (!a.needs[0] || mokaddon::indexOf(a.needs) >= 0) && !std::strpbrk(a.text, "\"$\t\n") && !std::strpbrk(a.label, "\"$\t\n");
        table = table && std::any_of(std::begin(mokaddon::kSettings), std::end(mokaddon::kSettings), [&](const auto &s) { return !std::strcmp(s.addon, a.id); });
    }
    for (const mokaddon::Setting &s : mokaddon::kSettings)
    {
        const std::string key = s.key;
        bool known = false;
        if (key.rfind("controls.", 0) == 0)
        {
            for (int o = 0; o < ctl::kOptCount; ++o)
                if (const auto &d = ctl::option(o); key.substr(9) == d.ini)
                    known = std::count(d.values.begin(), d.values.end(), s.base) && std::count(d.values.begin(), d.values.end(), s.start);
        }
        else if (const int i = optionIndexOf(s.key); i >= 0)
        {
            const int n = static_cast<int>(displayOptions()[static_cast<size_t>(i)].choices.size());
            known = s.base < n && s.start < n && s.first < n;
        }
        table = table && known && mokaddon::indexOf(s.addon) >= 0 && (!s.other[0] || mokaddon::indexOf(s.other) >= 0);
        if (!known)
            log += "      unknown setting or value: " + key + "\n";
    }
    check(table, "add-on table: every setting, value and id exists");

    // A file from before the add-ons.
    write("display.aspect=0\ngraphics.aa=5\ngraphics.frame_rate=3\ngraphics.render_res=3\ncontrols.modern_camera=0\n");
    GameSettings s = load();
    check(s.addons.on("hdr") && s.addons.shows("graphics.hdr") && s.get("graphics.aa") == 5 && s.get("graphics.frame_rate") == 3,
          "old settings file: everything available, values as they were");
    check(apply("all") && line("graphics.aa") == "5" && line("graphics.frame_rate") == "3" && line("controls.modern_camera") == "0" && line("addon.hdr") == "1",
          "old file, everything ticked: no value changes");
    // Nothing ticked, and back.
    check(apply("none"), "nothing ticked");
    s = load();
    check(s.get("display.aspect") == 1 && s.get("graphics.aa") == 0 && s.get("graphics.render_res") == 0 && s.get("graphics.frame_rate") == 1 &&
              s.get("graphics.auto_res") == 0 && s.get("display.filter") == 0,
          "nothing ticked: 4:3, native, 60 pictures, smooth enlarging");
    bool hidden = true;
    for (const mokaddon::Setting &t : mokaddon::kSettings)
        hidden = hidden && (t.first ? s.addons.shows(t.key) && s.addons.choices(t.key, 10) == t.first : !s.addons.shows(t.key));
    check(hidden && s.addons.shows("display.vsync") && s.addons.shows("controls.rumble"), "nothing ticked: exactly the rows of add-ons are hidden");
    check(line("graphics.aa") == "5" && line("graphics.frame_rate") == "3", "nothing ticked: the player's values stay in the file");
    IniFile ini;
    check(saveGameSettings(file, s, ini) && line("graphics.aa") == "5" && line("addon.hdr") == "0", "saving other settings keeps values and choice");
    check(apply("all") && load().get("graphics.aa") == 5 && load().get("graphics.frame_rate") == 3, "ticked again: the player's values are back");
    check(line("controls.modern_camera") == "0", "ticked again: what the player had switched off stays off");
    // A mix, and what goes together.
    check(apply("ray_tracing,fps_counter") && load().addons.on("resolution") && load().addons.on("ray_tracing") && !load().addons.on("hdr"),
          "ray tracing brings higher resolution with it");
    write("addon.ray_tracing=1\naddon.resolution=0\ngraphics.rt_occlusion=1\ngraphics.rt_shadows=1\ngraphics.rt_reflections=1\naddon.future=0\n");
    check(!load().addons.on("ray_tracing") && load().get("graphics.rt_occlusion") == 0 && load().get("graphics.rt_shadows") == 0 &&
              load().get("graphics.rt_reflections") == 0 && !load().addons.shows("graphics.rt_occlusion") && !load().addons.shows("graphics.rt_shadows") &&
              !load().addons.shows("graphics.rt_reflections"),
          "without higher resolution there is no ray tracing, and none of its rows");
    check(apply("smoothing") && load().addons.shows("graphics.auto_res") && !load().addons.shows("graphics.render_res"),
          "automatic resolution is also there for supersampling");
    check(line("addon.future") == "0", "an add-on of a later version is kept");
    // The one setting of earlier versions.
    write("graphics.ray_tracing=2\naddon.ray_tracing=1\naddons.used=ray_tracing,resolution\n");
    check(apply("ray_tracing") && line("graphics.rt_occlusion") == "1" && line("graphics.rt_shadows") == "1" && line("graphics.rt_reflections") == "0" &&
              line("graphics.ray_tracing") == "(none)",
          "old ray tracing setting: the player's choice stays, the old line goes");
    write("graphics.ray_tracing=3\naddon.ray_tracing=1\n");
    check(apply("none") && load().get("graphics.rt_shadows") == 0 && line("graphics.rt_reflections") == "1" && apply("ray_tracing") &&
              load().get("graphics.rt_reflections") == 1,
          "old ray tracing setting, unticked and ticked again: the choice is back");
    // New install.
    fs::remove(file, ec);
    check(apply("preset") && line("display.aspect") == "0" && line("graphics.render_res") == "1" && line("graphics.aa") == "2" &&
              line("graphics.frame_rate") == "1" && line("controls.modern_camera") == "0" && line("addon.hdr") == "0" && line("display.vsync") == "1" &&
              line("graphics.preset") == "0" && load().preset == mokpreset::kAutomatic,
          "new install with the usual choice, and automatic graphics");
    fs::remove(file, ec);
    check(apply("none") && line("display.aspect") == "1" && line("graphics.frame_rate") == "1" && line("controls.button_icons") == "2",
          "new install with nothing ticked");
    check(apply("modern_camera,resolution") && line("controls.modern_camera") == "1" && line("graphics.render_res") == "1" && line("graphics.aa") == "0",
          "ticked later for the first time: starts switched on");
    check(apply("none") && apply("none") && !load().addons.on("resolution"), "unticked twice");
    // What only works together: frame rate, frame generation, ray tracing, renderer.
    struct { const char *list, *rate, *fg, *rt, *renderer; } const sets[] = {
        {"high_fps", "3", "0", "0", "vulkan"},          {"high_fps,frame_generation", "1", "1", "0", "vulkan"},
        {"high_fps,ray_tracing", "1", "0", "1", "vulkan"}, {"all", "1", "1", "1", "vulkan"},
        {"preset", "1", "0", "0", "opengl"}};
    for (const auto &n : sets)
    {
        fs::remove(file, ec);
        check(apply(n.list) && line("graphics.frame_rate") == n.rate && line("graphics.frame_generation") == n.fg && line("graphics.rt_occlusion") == n.rt &&
                  line("graphics.rt_shadows") == "0" && line("graphics.rt_reflections") == "0" && line("graphics.ray_tracing") == "(none)" &&
                  line("renderer") == n.renderer && line("graphics.hdr") == "0",
              std::string("new install with ") + n.list + ": rate " + n.rate + ", generation " + n.fg + ", ray tracing " + n.rt + ", " + n.renderer);
    }
    write("renderer=opengl\ngraphics.frame_rate=0\naddon.high_fps=0\naddon.frame_generation=0\n");
    check(apply("all") && line("renderer") == "opengl" && line("graphics.frame_rate") == "0" && line("graphics.frame_generation") == "1" && message.find("Vulkan") != std::string::npos,
          "ticked later: renderer and frame rate are the player's and stay, with a hint");
    fs::remove(file, ec);
    apply("none");
    // Reset keeps the choice.
    check(resetPcSettings(file, message) && line("addon.widescreen") == "0" && load().get("display.aspect") == 1, "resetting the settings keeps the add-on choice");
    check(!apply("hdr,nonsense") && line("addon.hdr") == "0", "an unknown name changes nothing: " + message);
    check(writeAddonList(dir / "addons.txt") && fs::file_size(dir / "addons.txt", ec) > 500, "list for the installer");
    return failures;
}
} // namespace mokl
