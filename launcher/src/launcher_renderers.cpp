// See launcher_renderers.h.
#include "launcher_renderers.h"

#include <algorithm>
#include <fstream>

namespace mokl
{
namespace
{
constexpr const char *kFailed = "[renderer] ";
constexpr const char *kFailedEnd = " failed, drawing on the processor";

std::string quoted(const fs::path &p) { return "\"" + toUtf8(p) + "\""; }
std::string labels(unsigned set)
{
    std::string s;
    for (int i = 0; i < mokrenderer::kCount; ++i)
        if (set & mokrenderer::bit(i))
            s += (s.empty() ? "" : " and ") + std::string(mokrenderer::labelOf(i));
    return s.empty() ? mokrenderer::labelOf(mokrenderer::kProcessor) : s;
}
} // namespace

unsigned builtRenderers(const fs::path &runnerExe)
{
    fs::path file = runnerExe;
    file.replace_extension(L".renderers");
    std::ifstream in(file, std::ios::binary);
    std::string line;
    return std::getline(in, line) ? mokrenderer::setOf(line) : mokrenderer::kBoth;
}

PcCheck parsePcCheck(const std::string &text)
{
    PcCheck pc;
    std::string section;
    for (size_t at = 0; at < text.size();)
    {
        const size_t end = std::min(text.find('\n', at), text.size());
        std::string line = text.substr(at, end - at);
        at = end + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() > 2 && line.front() == '[' && line.back() == ']')
        {
            section = line.substr(1, line.size() - 2);
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (section == "pc")
        {
            if (key == "recommended")
                pc.recommended = value, pc.known = !value.empty();
            else if (key == "reason")
                pc.reason = value;
            else if (key == "notes")
                pc.notes = value;
            else if (key == "cards")
                pc.cards = value;
            else if (key == "ray_tracing")
                pc.rayTracing = value == "1";
            else if (key == "frame_generation")
                pc.frameGeneration = value == "1";
        }
        else if (const int i = mokrenderer::find(section); i >= 0)
        {
            PcCheck::One &r = pc.renderers[static_cast<size_t>(i)];
            if (key == "usable")
                r.usable = value == "1";
            else if (key == "reason")
                r.reason = value;
            else if (key == "gpu")
                r.gpu = value;
        }
    }
    return pc;
}

PcCheck runPcCheck(const fs::path &exe)
{
    std::error_code ec;
    ChildProcess process;
    std::string error;
    if (!fs::is_regular_file(exe, ec) || !process.start(L"\"" + exe.wstring() + L"\" --format ini", exe.parent_path(), {}, {}, error))
        return {};
    if (!process.wait(70000)) // its own limit is 15 seconds for each of four questions
    {
        process.kill();
        return {};
    }
    return process.exitCode() == 0 ? parsePcCheck(process.output()) : PcCheck();
}

VulkanProbe vulkanFrom(const PcCheck &pc)
{
    if (!pc.known || std::getenv("MOKL_FAKE_NO_VULKAN") || std::getenv("MOKL_FAKE_NO_RAY_QUERY")) // the last two: tests
        return probeVulkan();
    const PcCheck::One &r = pc.renderers[mokrenderer::kVulkan];
    VulkanProbe v;
    v.available = r.usable;
    v.deviceName = r.gpu;
    if (!r.usable)
        v.reason = r.reason;
    else if (!pc.rayTracing)
        v.rayTracingReason = r.gpu + " or its driver has no ray tracing (Vulkan ray query).";
    if (r.usable && !pc.frameGeneration)
        v.frameGenerationReason = r.gpu + " or its driver lacks what frame generation needs.";
    return v;
}

int rendererToStart(int wanted, unsigned built, const PcCheck &pc)
{
    const int used = mokrenderer::effective(wanted, built);
    if (used < 0 || pc.usable(used))
        return used;
    for (int i = 0; i < mokrenderer::kCount; ++i)
        if ((built & mokrenderer::bit(i)) && pc.usable(i))
            return i;
    return used; // the game tries, and then draws on the processor
}

RendererAdvice rendererAdvice(int wanted, unsigned built, const PcCheck &pc, const std::string &lastCards)
{
    if (!pc.known)
        return {};
    const int best = mokrenderer::find(pc.recommended), used = mokrenderer::effective(wanted, built), start = rendererToStart(wanted, built, pc);
    const bool missing = best >= 0 && !(built & mokrenderer::bit(best));
    const std::string where = " (Advanced tab, Change renderers).";
    if (used >= 0 && start != used)
        return {pc.renderers[static_cast<size_t>(used)].reason + " The game uses " + mokrenderer::labelOf(start) + " instead.", false};
    if (used >= 0 && !pc.usable(used))
    {
        const std::string why = pc.renderers[static_cast<size_t>(used)].reason;
        if (missing)
            return {why + " " + mokrenderer::labelOf(best) + " would run on this PC, but it is not installed" + where, true};
        return {why + " So the processor draws, at the PS2's own resolution.", false};
    }
    if (missing && !lastCards.empty() && lastCards != pc.cards) // once: another card
        return {std::string("Another graphics card was found: ") + mokrenderer::labelOf(best) + " would run on it and can be added" + where, false};
    return {};
}

std::string rendererFailure(const fs::path &log, const fs::path &runnerExe)
{
    std::error_code ec, ec2;
    const auto written = fs::last_write_time(log, ec), made = fs::last_write_time(runnerExe, ec2);
    std::ifstream in(log, std::ios::binary);
    if (ec || ec2 || written < made || !in)
        return {};
    std::string text(512u << 10, '\0'); // it is written when the game starts
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    text.resize(static_cast<size_t>(in.gcount()));
    const size_t end = text.find(kFailedEnd);
    const size_t begin = end == std::string::npos ? end : text.rfind(kFailed, end);
    if (begin == std::string::npos || text.find('\n', begin) < end)
        return {};
    const size_t name = begin + std::strlen(kFailed);
    return labels(mokrenderer::setOf(text.substr(name, end - name))) + " did not start in the last game, so the processor drew it, at the PS2's own resolution.";
}

RendererKit rendererKit(const fs::path &runnerExe)
{
    std::error_code ec;
    const fs::path root = runnerExe.parent_path().parent_path() / "kit";
    RendererKit kit{root / "python" / "python.exe", root / "mokbuild.py"};
    if (!fs::is_regular_file(kit.python, ec) || !fs::is_regular_file(kit.engine, ec))
        return {};
    for (int i = 0; i < mokrenderer::kCount; ++i)
        if (fs::is_regular_file(root / "runner" / mokrenderer::kRenderers[i].id / runnerExe.filename(), ec))
            kit.available |= mokrenderer::bit(i);
    return kit;
}

std::wstring rendererCommand(const RendererKit &kit, unsigned set)
{
    return fromUtf8(quoted(kit.python) + " -I -B " + quoted(kit.engine) + " renderer --set " + mokrenderer::listOf(set) + " --json").wstring();
}

std::string rendererCommandError(const std::string &output, unsigned long exitCode)
{
    if (exitCode == 0)
        return {};
    // The engine's last line: {"event": "error", ..., "text": "..."}, only ASCII, quotes and backslashes escaped.
    const size_t event = output.rfind("\"event\": \"error\"");
    const size_t at = event == std::string::npos ? event : output.find("\"text\": \"", event);
    if (at == std::string::npos)
        return "The renderers were not changed (code " + std::to_string(exitCode) + ").";
    std::string text;
    for (size_t i = at + 9; i < output.size() && output[i] != '"'; ++i)
    {
        if (output[i] != '\\' || i + 1 >= output.size())
            text += output[i];
        else if (output[++i] == 'u') // a letter of a folder name
            text += '?', i += 4;
        else
            text += output[i];
    }
    return "The renderers were not changed: " + text;
}

bool writeRendererList(const fs::path &file)
{
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    for (const mokrenderer::Info &r : mokrenderer::kRenderers)
        out << r.id << '\t' << r.word << '\t' << r.label << '\t' << (r.here ? 1 : 0) << '\n';
    out.close();
    return static_cast<bool>(out);
}

int runRendererSelfTest(const fs::path &dir, std::string &log)
{
    using namespace mokrenderer;
    int failures = 0;
    const auto check = [&](bool ok, const std::string &what) {
        log += (ok ? "PASS  " : "FAIL  ") + what + "\n";
        failures += ok ? 0 : 1;
    };
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "app", ec);
    const auto write = [](const fs::path &p, const std::string &text) {
        std::error_code e;
        fs::create_directories(p.parent_path(), e);
        std::ofstream(p, std::ios::binary | std::ios::trunc) << text;
    };
    constexpr unsigned V = bit(kVulkan), D = bit(kD3D11);

    // The table shared with the game.
    check(find("Vulkan ") == kVulkan && find("OPENGL") == kD3D11 && find("d3d11") == kD3D11 && find("d3d12") == kD3D12 && find("metal") == kProcessor && find("") == kProcessor,
          "renderer names: ids and words of the settings file");
    struct { int wanted; unsigned built; int used; } const rows[] = {
        {kVulkan, V | D, kVulkan}, {kD3D11, V | D, kD3D11}, {kProcessor, V | D, kD3D11}, {kD3D12, V | D, kD3D11}, {kD3D11, V, kVulkan},
        {kProcessor, V, kVulkan},  {kVulkan, D, kD3D11},    {kProcessor, D, kD3D11},     {kVulkan, 0u, kProcessor}, {kProcessor, 0u, kProcessor}};
    bool right = true;
    for (const auto &r : rows)
        right = right && effective(r.wanted, r.built) == r.used;
    check(right, "which renderer is used, for every wish and every build");
    check(listOf(V | D) == "vulkan,d3d11" && listOf(0u) == "cpu" && setOf("d3d11, vulkan") == (V | D) && setOf("cpu") == 0u && setOf("d3d11,later") == D, "lists of renderers");

    // What a build says it has.
    const fs::path exe = dir / "app" / "ps2EntryRunner.exe", has = dir / "app" / "ps2EntryRunner.renderers", ini = dir / "pc_settings.ini";
    write(exe, "x");
    check(builtRenderers(exe) == kBoth, "a build without the note has both, as before");
    write(has, "vulkan\r\n");
    check(builtRenderers(exe) == V, "a build with Vulkan only");
    write(has, "cpu\n");
    check(builtRenderers(exe) == 0u, "a build with the processor renderer only");

    // Saved settings with builds that lack the renderer they name.
    const auto line = [&] {
        IniFile f;
        f.load(ini);
        return f.get("renderer").value_or("(none)");
    };
    struct { const char *file; unsigned built; Renderer used; } const saved[] = {
        {"renderer=opengl\n", V, Renderer::Vulkan},      {"renderer=vulkan\n", D, Renderer::OpenGL},    {"renderer=d3d12\n", V | D, Renderer::OpenGL},
        {"renderer=d3d12\n", V, Renderer::Vulkan},       {"renderer=opengl\n", V | D, Renderer::OpenGL}, {"renderer=vulkan\n", V | D, Renderer::Vulkan}};
    for (const auto &t : saved)
    {
        write(ini, t.file);
        GameSettings s;
        s.built = t.built;
        IniFile f;
        loadGameSettings(ini, s, f);
        const bool used = s.used() == t.used;
        s.set("graphics.aa", 1);
        check(used && saveGameSettings(ini, s, f) && "renderer=" + line() + "\n" == t.file,
              "settings with " + std::string(t.file, std::strlen(t.file) - 1) + ", built " + listOf(t.built) + ": the right one is used and the line stays");
    }
    {
        GameSettings s;
        s.renderer = Renderer::Vulkan;
        s.built = D;
        check(rayTracingBlocked(s, true, "").find("not installed") != std::string::npos && frameGenerationBlocked(s, true, "").find("not installed") != std::string::npos,
              "ray tracing and frame generation say that Vulkan is not installed");
    }
    std::string message;
    for (const auto &[built, word] : {std::pair(V, "vulkan"), std::pair(D, "opengl"), std::pair(V | D, "opengl"), std::pair(0u, "opengl")})
    {
        write(ini, "renderer=d3d12\n");
        check(resetPcSettings(ini, message, built) && line() == word, "reset with " + listOf(built) + ": renderer=" + word);
    }
    // New installs: the renderer the setup chose; add-ons that need Vulkan ask for it only where it is.
    struct { const char *addons; unsigned built; int first; const char *word; } const fresh[] = {
        {"preset", V, kVulkan, "vulkan"}, {"preset", D, kD3D11, "opengl"}, {"preset", V | D, kVulkan, "vulkan"}, {"preset", V | D, kProcessor, "opengl"},
        {"all", D, kD3D11, "opengl"},     {"all", V | D, kD3D11, "vulkan"}, {"all", 0u, kProcessor, "opengl"}};
    for (const auto &t : fresh)
    {
        fs::remove(ini, ec);
        mokaddon::State w;
        check(addonsFromList(t.addons, w, message) && setAddons(ini, w, message, t.built, t.first) && line() == t.word,
              std::string("new install, add-ons ") + t.addons + ", built " + listOf(t.built) + ": renderer=" + t.word);
    }
    {
        write(ini, "renderer=vulkan\ngraphics.rt_shadows=1\naddon.ray_tracing=1\naddon.resolution=1\naddons.used=ray_tracing,resolution\n");
        mokaddon::State w;
        IniFile f;
        check(addonsFromList("ray_tracing", w, message) && setAddons(ini, w, message, D) && f.load(ini) && line() == "vulkan" && f.get("addon.ray_tracing") == "1" &&
                  f.get("graphics.rt_shadows") == "1" && message.find("not installed") != std::string::npos,
              "Vulkan taken out: the add-on, its values and the wish stay in the file");
    }

    // The check of the PC.
    const std::string both = "[pc]\r\nrecommended=vulkan\r\nreason=Fine.\r\nnotes=One card.\r\ncards=10de:2216\r\nray_tracing=1\r\nframe_generation=1\r\n"
                             "[vulkan]\r\nusable=1\r\nreason=Runs on A.\r\ngpu=A\r\n[d3d11]\r\nusable=1\r\nreason=Runs on A.\r\ngpu=A\r\n[cpu]\r\nusable=1\r\n";
    const auto with = [](std::string s, const std::string &from, const std::string &to) {
        const size_t p = s.find(from);
        return p == std::string::npos ? "" : s.replace(p, from.size(), to);
    };
    const PcCheck good = parsePcCheck(both), noVulkan = parsePcCheck(with(with(both, "recommended=vulkan", "recommended=d3d11"), "[vulkan]\r\nusable=1\r\nreason=Runs on A.", "[vulkan]\r\nusable=0\r\nreason=No driver.")),
                  noD3d = parsePcCheck(with(both, "[d3d11]\r\nusable=1\r\nreason=Runs on A.", "[d3d11]\r\nusable=0\r\nreason=Too old.")), none = parsePcCheck("");
    check(good.known && good.recommended == "vulkan" && good.reason == "Fine." && good.notes == "One card." && good.cards == "10de:2216" && good.usable(kVulkan) && good.usable(kD3D11) &&
              !good.usable(kD3D12) && good.renderers[kVulkan].gpu == "A",
          "answer of the check read");
    check(!none.known && none.usable(kVulkan) && !parsePcCheck("[pc]\r\nrecommended=\r\n").known && !runPcCheck(dir / "none.exe").known, "no answer: nothing is ruled out");
    check(vulkanFrom(good).available && vulkanFrom(good).rayTracingReason.empty() && vulkanFrom(noVulkan).reason == "No driver." &&
              !vulkanFrom(parsePcCheck(with(both, "ray_tracing=1", "ray_tracing=0"))).rayTracingReason.empty() &&
              !vulkanFrom(parsePcCheck(with(both, "frame_generation=1", "frame_generation=0"))).frameGenerationReason.empty(),
          "and handed on to the settings rows");
    check(rendererToStart(kVulkan, V | D, good) == kVulkan && rendererToStart(kVulkan, V | D, noVulkan) == kD3D11 && rendererToStart(kD3D11, V | D, noD3d) == kVulkan &&
              rendererToStart(kVulkan, V, noVulkan) == kVulkan && rendererToStart(kVulkan, 0u, good) == kProcessor && rendererToStart(kVulkan, V | D, none) == kVulkan,
          "a renderer that cannot run is passed over when another one is installed");
    check(rendererAdvice(kVulkan, V, good, "").text.empty() && rendererAdvice(kVulkan, V, none, "x").text.empty() && rendererAdvice(kD3D11, D, good, "10de:2216").text.empty(),
          "nothing to say when all is well");
    const RendererAdvice needs = rendererAdvice(kVulkan, V, noVulkan, "10de:2216"), other = rendererAdvice(kVulkan, V | D, noVulkan, ""), card = rendererAdvice(kD3D11, D, good, "8086:4680"),
                         cpu = rendererAdvice(kVulkan, 0u, good, "8086:4680");
    check(needs.urgent && needs.text.find("No driver. Direct3D 11 would run") == 0, "the only one installed cannot run: " + needs.text);
    check(!other.urgent && other.text.find("uses Direct3D 11 instead") != std::string::npos, "the other one takes over: " + other.text);
    check(!card.urgent && card.text.find("Vulkan would run on it") != std::string::npos && !cpu.text.empty(), "another graphics card: " + card.text);

    // The game's own word on it.
    const fs::path gameLog = dir / "last_run.log";
    write(gameLog, "[vk] x\n[renderer] vulkan failed, drawing on the processor\nmore\n");
    check(rendererFailure(gameLog, exe).find("Vulkan did not start") == 0, "the game's log: " + rendererFailure(gameLog, exe));
    write(gameLog, "[renderer] d3d11 is not in this build (built: vulkan)\nx failed, drawing on the processor?\n");
    check(rendererFailure(gameLog, exe).empty() && rendererFailure(dir / "none.log", exe).empty(), "a game without that failure");
    write(gameLog, "[renderer] d3d11 failed, drawing on the processor\n");
    fs::last_write_time(exe, fs::last_write_time(gameLog) + std::chrono::hours(1), ec);
    check(rendererFailure(gameLog, exe).empty(), "a log from before the renderers were changed does not count");

    // Changing them.
    check(!rendererKit(exe), "a copy built from source has no kit");
    for (const char *n : {"python/python.exe", "mokbuild.py", "runner/cpu/ps2EntryRunner.exe", "runner/vulkan/ps2EntryRunner.exe", "runner/d3d11/ps2EntryRunner.exe"})
        write(dir / "kit" / n, "x");
    const RendererKit kit = rendererKit(exe);
    check(kit && kit.available == (V | D), "an installed copy offers what its kit has");
    check(rendererCommand(kit, V | D).ends_with(L"mokbuild.py\" renderer --set vulkan,d3d11 --json") && rendererCommand(kit, 0u).ends_with(L"--set cpu --json"), "command for the engine");
    check(rendererCommandError("{\"event\": \"done\"}\n", 0).empty() && rendererCommandError("{\"event\": \"error\", \"code\": 7, \"text\": \"the \\\"game\\\" runs\"}\n", 7).ends_with("the \"game\" runs") &&
              rendererCommandError("", 3).find("code 3") != std::string::npos,
          "what the engine answers");
    check(writeRendererList(dir / "renderers.txt") && fs::file_size(dir / "renderers.txt", ec) > 60, "list for the installer");
    return failures;
}
} // namespace mokl
