// Mark of Kri PC port launcher (Win32 + Direct3D 11 + Dear ImGui).
//
//   MarkOfKriLauncher.exe                     normal start; config next to the exe, else the launcher.ini of the
//                                             nearest parent folder (a build inside the source folder)
//   MarkOfKriLauncher.exe --root <dir>        use <dir> for launcher.ini / shader_stamp.txt and defaults
//   MarkOfKriLauncher.exe --selftest [<dir>]  headless checks; log in <dir>/selftest.log; exit code 0 = pass
//   MarkOfKriLauncher.exe --snapshot <file.bmp> [--frames N] [--snapshot-prep]
//                         renders N frames in a hidden window, saves the picture, exits
//                         (--tab 0..8 picks the tab, --ask-reset shows the reset question,
//                         --wizard shows the setup wizard, --renderers the pop-up to change them;
//                         --keys "down pad-down enter mouse:300,400 click ..." presses these first, six frames each)
//   MarkOfKriLauncher.exe --reset-pc-settings   default settings (old file kept as .bak), then exit
//   MarkOfKriLauncher.exe --uitest <dir>        hidden-window check of press-to-bind; log in <dir>/uitest.log
//                         (--crash-report shows the message after a crash of the game; --iso <disc.iso>: with the game's look)
//   MarkOfKriLauncher.exe --make-icon <disc.iso> <file.ico>  the icon, drawn from the game's own art; exit code 0 = written
// For the installer: --set-addons <list> [--settings <pc_settings.ini>] [--renderer <id>], --list-addons <file>, --list-renderers <file>.
// MOK_LAUNCHER_CRASH_TEST=<kind>[,<seconds>] (environment) makes the launcher itself crash: docs/crash_reports.md.
// The update check only runs when the user clicks it or has ticked it in the Updates tab.
// Holding Shift while the launcher starts asks whether to reset the settings.
#include "launcher_core.h"
#include "launcher_crash.h"
#include "launcher_disc.h"
#include "launcher_icon.h"
#include "launcher_look.h"
#include "launcher_mods.h"
#include "launcher_renderers.h"
#include "launcher_sys.h"
#include "launcher_ui.h"
#include "launcher_apply.h"
#include "launcher_update.h"
#include "launcher_window.h"
#include "mok_crash_report.h"

#include <windows.h>
#include <dwmapi.h>
#include <xinput.h>
#include <shellapi.h>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "imgui_internal.h" // --uitest reads the focused item's id

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace mokl;

namespace
{
// The icon from the art on the player's disc: the sign of the main menu, or the logo's letter where that cannot be drawn.
bool makeGameIcon(const fs::path &iso, const fs::path &file)
{
    GameLook look;
    if (!makeShortcutIcon(iso, ShortcutDesign::Emblem, look.icon) && !loadGameLook(iso, look))
        return false;
    return writeGameIcon(look, file);
}

void showWindowIcon(HWND hwnd, const fs::path &icon) // from any thread
{
    for (const auto &[which, cx, cy] : {std::array<int, 3>{ICON_BIG, SM_CXICON, SM_CYICON}, std::array<int, 3>{ICON_SMALL, SM_CXSMICON, SM_CYSMICON}})
        if (HANDLE h = LoadImageW(nullptr, icon.c_str(), IMAGE_ICON, GetSystemMetrics(cx), GetSystemMetrics(cy), LR_LOADFROMFILE))
            PostMessageW(hwnd, WM_SETICON, static_cast<WPARAM>(which), reinterpret_cast<LPARAM>(h));
}

// Takes the look from the disc image, once. The icon goes beside the game's program, for the window and shortcuts.
void useGameLook(const fs::path &iso, const fs::path &elf, HWND hwnd, bool writeIcon)
{
    if (g_gameFont)
        return;
    GameLook look;
    if (!loadGameLook(iso, look))
        return;
    showGameLook(look);
    std::error_code ec;
    const fs::path icon = gameIconPath(elf);
    if (!writeIcon || !fs::is_regular_file(elf, ec))
        return;
    if (fs::is_regular_file(icon, ec))
        showWindowIcon(hwnd, icon);
    else // drawing it takes about a second
        std::thread([iso, icon, hwnd] {
            if (makeGameIcon(iso, icon))
                showWindowIcon(hwnd, icon);
        }).detach();
}

// ---------------------------------------------------------------------------------------------
// Controller (XInput)
// ---------------------------------------------------------------------------------------------
int g_fakePad = -1; // --uitest: the input "held" instead of reading a controller

struct PadPoll
{
    int input = ctl::kPadNone; // first input held on any connected controller
    bool connected[4] = {};
};
PadPoll pollPads(int triggerPct)
{
    PadPoll r;
    if (g_fakePad >= 0)
    {
        r.input = g_fakePad;
        return r;
    }
    using GetState = DWORD(WINAPI *)(DWORD, XINPUT_STATE *);
    static const GetState getState = [] {
        HMODULE m = LoadLibraryW(L"xinput1_4.dll");
        if (!m)
            m = LoadLibraryW(L"xinput9_1_0.dll");
        if (!m)
            return static_cast<GetState>(nullptr);
        // Ordinal 100 (XInputGetStateEx) also reports the GUIDE button.
        FARPROC f = GetProcAddress(m, reinterpret_cast<LPCSTR>(100));
        if (!f)
            f = GetProcAddress(m, "XInputGetState");
        return reinterpret_cast<GetState>(reinterpret_cast<void *>(f));
    }();
    if (!getState)
        return r;
    for (DWORD i = 0; i < 4; ++i)
    {
        XINPUT_STATE st = {};
        if (getState(i, &st) != ERROR_SUCCESS)
            continue;
        r.connected[i] = true;
        if (r.input == ctl::kPadNone)
            r.input = ctl::padFromXInput(st.Gamepad.wButtons, st.Gamepad.bLeftTrigger, st.Gamepad.bRightTrigger, triggerPct);
    }
    return r;
}

// Press-to-bind. While it runs, and until what was pressed is let go, Dear ImGui's keyboard and
// controller navigation is off so the press cannot also move the focus or press a button.
struct Capture
{
    bool active = false;
    bool keyboard = true;
    int action = -1;
    bool released = false; // controller: everything let go since the capture began
    std::chrono::steady_clock::time_point start;
    bool suppress = false;
    std::vector<WPARAM> held; // keys swallowed and not yet released
};
constexpr double kCaptureSeconds = 6.0; // as the game

// ---------------------------------------------------------------------------------------------
// Launcher state
// ---------------------------------------------------------------------------------------------
enum class Prep
{
    Unknown, // not decided yet
    NotNeeded,
    Needed,
    Running,
    Ok,
    Failed,
};

// First-run setup: the disc check and its result.
struct Wizard
{
    bool openRequest = false;
    bool open = false;
    DiscJob job;
    fs::path iso;      // the image being checked
    DiscResult result; // valid when hasResult
    bool hasResult = false;
};

struct App
{
    Wizard wizard;
    std::vector<ModEntry> mods;
    UpdateJob updateJob;
    UpdateResult update; // valid when updateKnown
    bool updateKnown = false;
    DownloadJob download;
    std::string updateNote; // why it was not installed, or what the last update did
    bool updateGood = false, askUpdate = false, askOldBack = false;
    bool autoPrepDone = false;
    fs::path root; // launcher.ini, shader_stamp.txt
    fs::path cfgFile, stampFile;
    LauncherConfig cfg;
    GameSettings settings;
    IniFile settingsIni;
    std::string gpuId, gpuName;
    int hdrState = -1;

    bool vulkanKnown = false;
    VulkanProbe vulkan;
    mokpreset::Pc presetPc; // for Automatic, as the game finds it

    // Renderers (launcher_renderers.h). pc is filled together with vulkan.
    std::future<std::pair<PcCheck, VulkanProbe>> pcFuture;
    PcCheck pc;
    RendererKit kit;
    ChildProcess rendererJob; // the engine changes what is installed
    bool rendererJobActive = false;
    bool openRendererPopup = false;
    unsigned rendererTicked = 0u; // in the pop-up
    bool testWindow = false;      // --snapshot: writes nothing
    bool audible = false;         // not in hidden test windows
    std::string rendererNotice;   // about the last game or this PC, on the Advanced tab

    Prep prep = Prep::Unknown;
    ChildProcess prepProcess;
    std::chrono::steady_clock::time_point prepStart;
    double prepSeconds = 0.0;
    std::string prepLog, prepError;
    bool playAfterPrep = false;
    bool openPrepPopup = false;
    double prepOkShownAt = -1.0;

    std::string statusLine;
    bool statusIsError = false;
    bool requestPlay = false;
    bool quit = false;
    bool openResetPopup = false;
    Capture capture;
    std::string bindMessage;
    PadPoll pads;
    int monitorCount = 1;
    int currentTab = 0;
    int selectTab = -1; // tab to switch to on the next frame
    const char *help = nullptr;
    int framesDrawn = 0;
    HWND hwnd = nullptr;
    ChildProcess game;
    bool gameRunningHidden = false;
    std::set<std::string> reportsBefore; // names of the crash reports there were when the game started
    CrashReport crash;                   // what the message after a crash is about
    bool openCrashPopup = false;
    bool crashCopied = false;
    bool crashSend = false; // the message shows what would go to GitHub
    bool crashNoBrowser = false;
    int crashPage = -1; // the page drawn last: a new one puts the focus on its first button
    int crashCount = 0; // reports there are, for the Advanced tab

    fs::path crashFolder() const
    {
        const std::vector<CrashReport> all = listCrashReports(cfg);
        return all.empty() ? crashReportsDir(cfg) : all[0].folder.parent_path();
    }
    // Shows the newest crash report the player has not been told about. True when there is one.
    bool lookForCrashReports()
    {
        const std::vector<CrashReport> all = listCrashReports(cfg);
        crashCount = static_cast<int>(all.size());
        const auto unseen = std::find_if(all.begin(), all.end(), [](const CrashReport &r) { return !r.seen; });
        if (unseen == all.end())
            return false;
        crash = *unseen;
        crashCopied = crashSend = crashNoBrowser = false;
        openCrashPopup = true;
        markCrashReportsSeen(all);
        return true;
    }
    // After the game ended: its own report, or a short one when it had no chance to write one.
    bool gameEnded()
    {
        const std::string problem = exitCodeProblem(game.exitCode());
        const std::vector<CrashReport> all = listCrashReports(cfg);
        const bool reported = std::any_of(all.begin(), all.end(), [&](const CrashReport &r) { return !reportsBefore.contains(r.name); });
        if (!problem.empty() && !reported)
        {
            mokcrash::setDirectory(toUtf8(crashReportsDir(cfg)).c_str(), toUtf8(cfg.pcSettingsPath()).c_str());
            mokcrash::reportOther(problem.c_str(), toUtf8(cfg.runnerExe).c_str(), installedVersion(cfg.runnerExe).c_str(),
                                  toUtf8(cfg.gameDir / "last_run.log").c_str());
        }
        return lookForCrashReports();
    }

    void beginCapture(bool keyboard, int action)
    {
        capture.active = true;
        capture.keyboard = keyboard;
        capture.action = action;
        capture.released = false;
        capture.start = std::chrono::steady_clock::now();
        bindMessage = keyboard ? "Press the new key (Esc cancels)." : "Press the new controller button (Esc cancels).";
    }
    void endCapture(const std::string &message)
    {
        capture.active = false;
        capture.suppress = true;
        bindMessage = message;
    }
    void applyBinding(const ctl::Message &m)
    {
        bindMessage = m.text;
        if (m.changed)
            saveSettings();
    }
    bool psNames() const { return settings.controls.opt[ctl::kOptPadLabels] == 2; }

    bool filterKey(UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg)
        {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        {
            const bool repeat = (lp & (1 << 30)) != 0;
            if (!capture.active)
                return capture.suppress && repeat;
            if (repeat)
                return true;
            capture.held.push_back(wp);
            const int sc = ctl::scancodeFromMessage(static_cast<uint32_t>(lp),
                                                    static_cast<int>(MapVirtualKeyW(static_cast<UINT>(wp), MAPVK_VK_TO_VSC)));
            if (wp == VK_CONTROL && !(HIWORD(lp) & KF_EXTENDED))
            {
                // AltGr sends a left Ctrl first: ignore it, as GLFW does.
                MSG next;
                if (PeekMessageW(&next, nullptr, 0, 0, PM_NOREMOVE) &&
                    (next.message == WM_KEYDOWN || next.message == WM_SYSKEYDOWN) && next.wParam == VK_MENU &&
                    (HIWORD(next.lParam) & KF_EXTENDED) && next.time == static_cast<DWORD>(GetMessageTime()))
                    return true;
            }
            const int code = ctl::keyFromScancode(sc);
            if (code == 256) // Esc
                endCapture("Not changed.");
            else if (capture.keyboard)
            {
                if (!code)
                    bindMessage = "That key cannot be bound. Press another (Esc cancels).";
                else
                {
                    const ctl::Message m = ctl::assignKey(settings.controls, capture.action, code);
                    endCapture(m.text);
                    if (m.changed)
                        saveSettings();
                }
            }
            return true;
        }
        case WM_KEYUP: // passed on, so Dear ImGui never thinks a key is stuck down
        case WM_SYSKEYUP:
            std::erase(capture.held, wp);
            return false;
        case WM_CHAR:
        case WM_SYSCHAR:
            return capture.active || capture.suppress;
        case WM_KILLFOCUS:
            if (capture.active)
                endCapture("Not changed.");
            capture.held.clear();
            return false;
        }
        return false;
    }

    // Once per frame, before Dear ImGui's NewFrame.
    void updateInput()
    {
        pads = pollPads(settings.controls.opt[ctl::kOptTrigger]);
        if (capture.active)
        {
            if (std::chrono::duration<double>(std::chrono::steady_clock::now() - capture.start).count() > kCaptureSeconds)
                endCapture("Not changed.");
            else if (!capture.keyboard)
            {
                if (!capture.released)
                    capture.released = pads.input == ctl::kPadNone;
                else if (pads.input != ctl::kPadNone)
                {
                    const ctl::Message m = ctl::assignPad(settings.controls, capture.action, pads.input, psNames());
                    endCapture(m.text);
                    if (m.changed)
                        saveSettings();
                }
            }
        }
        else if (capture.suppress && capture.held.empty() && pads.input == ctl::kPadNone)
            capture.suppress = false;
        constexpr ImGuiConfigFlags nav = ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        ImGuiIO &io = ImGui::GetIO();
        if (capture.active || capture.suppress)
            io.ConfigFlags &= ~nav;
        else
            io.ConfigFlags |= nav;
    }

    // Works Automatic out again: its settings depend on the PC, the monitor, the renderer and what else is on.
    void refreshPreset()
    {
        if (settings.preset == mokpreset::kAutomatic)
            choosePreset(mokpreset::kAutomatic);
    }
    void choosePreset(int preset)
    {
        if (preset == mokpreset::kAutomatic)
            presetPc = mokpreset::queryPc(settings.get("display.monitor"));
        presetPc.above60 = startRenderer() == mokrenderer::kVulkan;
        settings.choosePreset(preset, presetPc);
    }

    void resetAll()
    {
        std::string message;
        const bool ok = resetPcSettings(cfg.pcSettingsPath(), message, settings.built);
        loadGameSettings(cfg.pcSettingsPath(), settings, settingsIni);
        refreshPrepState();
        bindMessage.clear();
        setStatus(message, !ok);
    }

    void load()
    {
        cfgFile = root / "launcher.ini";
        stampFile = root / "shader_stamp.txt";
        cfg.load(cfgFile, root);
        readRenderers();
        loadGameSettings(cfg.pcSettingsPath(), settings, settingsIni);
        gpuId = gpuIdentity(&gpuName);
        hdrState = windowsHdrState();
        monitorCount = std::max(1, GetSystemMetrics(SM_CMONITORS));
        startPcCheck();
        refreshPreset();
        if (!rendererNotice.empty())
            setStatus(rendererNotice, true);
        refreshPrepState();
        mods = scanMods(cfg.modsDir());
    }
    void readRenderers()
    {
        settings.built = builtRenderers(cfg.runnerExe);
        kit = rendererKit(cfg.runnerExe);
        rendererNotice = rendererFailure(cfg.gameDir / "last_run.log", cfg.runnerExe);
    }
    void startPcCheck()
    {
        vulkanKnown = false;
        pcFuture = std::async(std::launch::async, [] {
            PcCheck check = runPcCheck(exeDirectory() / "MokPcCheck.exe");
            VulkanProbe probe = vulkanFrom(check);
            return std::pair(std::move(check), std::move(probe));
        });
    }
    void pollRenderers()
    {
        if (!vulkanKnown && pcFuture.valid() && pcFuture.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        {
            std::tie(pc, vulkan) = pcFuture.get();
            vulkanKnown = true;
            refreshPreset(); // Vulkan may not run here
            const RendererAdvice advice = rendererAdvice(settings.wanted(), settings.built, pc, cfg.cards);
            if (!advice.text.empty())
            {
                rendererNotice = advice.text;
                setStatus(advice.text, advice.urgent);
            }
            if (advice.urgent && kit)
                askForRenderers();
            if (pc.known && pc.cards != cfg.cards && !testWindow)
            {
                cfg.cards = pc.cards;
                saveConfig();
            }
            refreshPrepState();
        }
        if (rendererJobActive && rendererJob.finished())
        {
            rendererJobActive = false;
            const std::string error = rendererCommandError(rendererJob.output(), rendererJob.exitCode());
            readRenderers();
            refreshPrepState();
            setStatus(error.empty() ? "Installed now: " + installedRenderers() + "." : error, !error.empty());
        }
    }
    std::string installedRenderers() const
    {
        std::string s;
        for (int i = 0; i < mokrenderer::kCount; ++i)
            if (settings.built & mokrenderer::bit(i))
                s += (s.empty() ? "" : ", ") + std::string(mokrenderer::labelOf(i));
        return s.empty() ? "the processor renderer only" : s;
    }
    void askForRenderers() // the pop-up, with a sensible choice ticked
    {
        rendererTicked = settings.built;
        const int best = pc.known ? mokrenderer::find(pc.recommended) : mokrenderer::kProcessor;
        if (rendererAdvice(settings.wanted(), settings.built, pc, cfg.cards).urgent && best >= 0)
            rendererTicked = mokrenderer::bit(best);
        openRendererPopup = true;
    }
    void changeRenderers(unsigned set)
    {
        std::string error;
        if (!rendererJob.start(rendererCommand(kit, set), kit.engine.parent_path().parent_path(), {}, {}, error))
        {
            setStatus("The renderers were not changed: " + error, true);
            return;
        }
        rendererJobActive = true;
        setStatus("Changing the renderers...", false);
    }
    // For one start of the game: another installed renderer when the wanted one cannot run here. The settings file stays.
    int startRenderer() const { return rendererToStart(settings.wanted(), settings.built, pc); }
    std::vector<std::pair<std::wstring, std::wstring>> gameEnvironment(std::vector<std::pair<std::wstring, std::wstring>> env = {}) const
    {
        const int r = startRenderer();
        if (r != mokrenderer::effective(settings.wanted(), settings.built))
            env.emplace_back(L"PS2X_RENDERER", fromUtf8(mokrenderer::wordOf(r)).wstring());
        return env;
    }
    bool elfExists() const
    {
        std::error_code ec;
        return fs::is_regular_file(cfg.elfFile(), ec);
    }
    bool gameFilesReady() const { return isoExists() && elfExists(); }
    void saveModList()
    {
        if (!saveMods(cfg.modsDir(), mods))
            setStatus("Could not write " + toUtf8(cfg.modsDir() / kModListFile), true);
    }
    void startDiscCheck(const fs::path &iso)
    {
        wizard.iso = iso;
        wizard.hasResult = false;
        // Always the standard place: the game keeps its memory cards next to the executable.
        wizard.job.start(iso, (cfg.gameDir / kElfArgument).lexically_normal(), markOfKriDisc());
    }
    void chooseDisc()
    {
        const fs::path p = browseForIso(hwnd, cfg.isoPath);
        if (p.empty())
            return;
        wizard.openRequest = !wizard.open;
        startDiscCheck(fs::absolute(p));
    }
    void acceptDisc()
    {
        cfg.isoPath = wizard.iso;
        cfg.elfPath = (cfg.gameDir / kElfArgument).lexically_normal();
        saveConfig();
        setStatus("The game files are set up.", false);
        refreshPrepState();
    }
    void pollJobs()
    {
        if (wizard.job.done())
        {
            wizard.result = wizard.job.take();
            wizard.hasResult = wizard.result.status != DiscStatus::Cancelled;
            if (wizard.result.status == DiscStatus::Ok)
                acceptDisc(); // another image waits for the user's choice
            if (wizard.result.status == DiscStatus::Ok)
                useGameLook(cfg.isoPath, cfg.elfFile(), hwnd, true);
        }
        pollDownload();
        if (updateJob.done())
        {
            update = updateJob.take();
            updateKnown = true;
            if (update.ok && update.available)
                setStatus("Version " + update.release.tag + " is available. See the Updates tab.", false);
        }
    }
    // <install>, when this launcher belongs to one made by the setup; else empty: there is nothing an update could replace.
    fs::path installFolder() const
    {
        std::error_code ec;
        const fs::path at = exeDirectory().parent_path();
        return fs::exists(at / "uninstall.exe", ec) && fs::exists(at / "payload.json", ec) && fs::exists(at / "kit" / "mokbuild.py", ec) &&
                       fs::equivalent(cfg.runnerExe.parent_path(), exeDirectory(), ec)
                   ? at
                   : fs::path();
    }
    void readUpdateResult() // of the updater, once
    {
        const fs::path at = installFolder();
        if (at.empty())
            return;
        std::error_code ec;
        const fs::path file = updateFolder(at) / "result.txt";
        std::ifstream in(file, std::ios::binary);
        std::string line;
        if (std::getline(in, line) && line.size() > 2u)
        {
            updateGood = line[0] == '1';
            updateNote = line.substr(2);
            setStatus(updateNote, !updateGood);
        }
        in.close();
        fs::remove(file, ec);
        fs::remove(updateFolder(at) / "MokUpdate.exe", ec); // it may still be ending: then the next start does it
        askOldBack = oldVersionKept(at) && !updating(); // the setup can open the launcher before the updater has finished
    }
    void pollDownload()
    {
        if (!download.done())
            return;
        std::string error;
        const fs::path setup = download.take(error);
        ReleaseFile file;
        if (setup.empty())
            updateNote = error.empty() ? "The download was stopped. Nothing was changed." : error;
        else if (findSetup(update.release, file, error) && startApplying(setup, file, toUtf8(setup.stem()).substr(sizeof("MarkOfKri_Setup_") - 1u), installFolder(), error))
            quit = true;
        else
            updateNote = error;
        updateGood = false;
        if (!quit)
            setStatus(updateNote, true);
    }
    void checkForUpdates()
    {
        updateKnown = false;
        updateJob.start(installedVersion(cfg.runnerExe));
    }
    void saveSettings()
    {
        refreshPreset();
        if (!saveGameSettings(cfg.pcSettingsPath(), settings, settingsIni))
            setStatus("Could not write " + toUtf8(cfg.pcSettingsPath()), true);
    }
    void changeAddons(const mokaddon::State &wanted)
    {
        std::string message;
        const bool ok = setAddons(cfg.pcSettingsPath(), wanted, message, settings.built);
        loadGameSettings(cfg.pcSettingsPath(), settings, settingsIni);
        refreshPreset();
        setStatus(message, !ok);
    }
    void saveConfig()
    {
        if (!cfg.save(cfgFile))
            setStatus("Could not write " + toUtf8(cfgFile), true);
    }
    void setStatus(const std::string &s, bool error)
    {
        statusLine = s;
        statusIsError = error;
        if (!s.empty())
            mokcrash::log(s.c_str());
    }
    bool runnerExists() const { return fs::exists(cfg.runnerExe); }
    bool isoExists() const { return !cfg.isoPath.empty() && fs::is_regular_file(cfg.isoPath); }
    std::string currentStamp() const { return computeStamp(cfg.runnerExe, startRenderer() == mokrenderer::kVulkan ? Renderer::Vulkan : Renderer::OpenGL, gpuId); }
    void refreshPrepState()
    {
        if (prep == Prep::Running)
            return;
        if (!runnerExists())
            prep = Prep::Unknown;
        else
            prep = readStampFile(stampFile) == currentStamp() ? Prep::NotNeeded : Prep::Needed;
    }
    void startPrep()
    {
        prepLog.clear();
        prepError.clear();
        std::string err;
        // Same command line as Play, so the game finds its files; PS2X_GFX_SELFCHECK=1 makes it
        // open the window, compile the picture shaders, report and exit (mokpc::shaderSelfCheck).
        if (!prepProcess.start(buildGameCommandLine(cfg.runnerExe, cfg.isoPath, cfg.elfArgument()), cfg.gameDir,
                               gameEnvironment({{L"PS2X_GFX_SELFCHECK", L"1"}}), {}, err))
        {
            prep = Prep::Failed;
            prepError = err;
        }
        else
        {
            prep = Prep::Running;
            prepStart = std::chrono::steady_clock::now();
        }
        openPrepPopup = true;
        prepOkShownAt = -1.0;
    }
    void pollPrep()
    {
        if (prep != Prep::Running)
            return;
        prepSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - prepStart).count();
        if (prepSeconds > 180.0 && prepProcess.running())
        {
            prepProcess.kill();
            prepError = "The game did not finish preparing within 3 minutes.";
        }
        if (!prepProcess.finished())
            return;
        prepLog = prepProcess.output();
        const int verdict = parseSelfCheckOutput(prepLog);
        if (verdict == 1)
        {
            prep = Prep::Ok;
            writeStampFile(stampFile, currentStamp());
        }
        else
        {
            prep = Prep::Failed;
            lookForCrashReports(); // shown when the message about the shaders is closed
            if (prepError.empty())
                prepError = verdict == 0 ? "Some picture shaders failed to compile."
                                         : "The game closed without reporting a result (exit code " +
                                               std::to_string(prepProcess.exitCode()) + ").";
        }
    }
    bool launchGame()
    {
        std::string err;
        saveSettings();
        saveConfig();
        const fs::path log = cfg.gameDir / "last_run.log";
        reportsBefore.clear();
        for (const CrashReport &r : listCrashReports(cfg))
            reportsBefore.insert(r.name);
        if (!game.start(buildGameCommandLine(cfg.runnerExe, cfg.isoPath, cfg.elfArgument()), cfg.gameDir, gameEnvironment(), log, err))
        {
            setStatus(err, true);
            return false;
        }
        setStatus("The game is running. Its log is in " + toUtf8(log), false);
        return true;
    }
};

std::string fileSizeText(const fs::path &p)
{
    std::error_code ec;
    const auto size = fs::file_size(p, ec);
    if (ec)
        return {};
    char b[64];
    const double mb = static_cast<double>(size) / (1024.0 * 1024.0);
    if (mb >= 1024.0)
        std::snprintf(b, sizeof(b), "%.2f GB", mb / 1024.0);
    else
        std::snprintf(b, sizeof(b), "%.1f MB", mb);
    return b;
}

void helpOnFocus(App &app, const char *text)
{
    if (ImGui::IsItemHovered() || ImGui::IsItemFocused())
        app.help = text;
}

// ---------------------------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------------------------
void labelCell(const char *label, float labelW, bool lit = false) // lit: its control is the chosen one
{
    ImGui::AlignTextToFramePadding();
    const float wide = ImGui::CalcTextSize(label).x, room = labelW - ImGui::GetFontSize() * 0.5f;
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * (wide > room ? std::max(0.6f, room / wide) : 1.0f)); // never under its control
    ui::label(label, lit);
    ImGui::PopFont();
    ImGui::SameLine(labelW);
}

// One pc_settings.ini option as a combo box.
void optionRow(App &app, const char *key, float labelW, float comboW)
{
    const int i = optionIndexOf(key);
    const DisplayOption &o = displayOptions()[static_cast<size_t>(i)];
    if (!app.settings.addons.shows(key))
        return;
    const int v = app.settings.get(key);
    const std::string k = key;
    // The same rows the game greys out.
    const bool borderless = k == "display.resolution" && app.settings.get("display.window_mode") == 1;
    const bool hdrOff = k.rfind("graphics.hdr_", 0) == 0 && app.settings.get("graphics.hdr") == 0;
    // Monitor: offer the connected screens (the game uses the last one for a higher number).
    const int count = k == "display.monitor" ? std::min(app.monitorCount, static_cast<int>(o.choices.size()))
                                             : app.settings.addons.choices(key, static_cast<int>(o.choices.size()));
    ImGui::PushID(key);
    labelCell(o.label, labelW, ui::lit(ImGui::GetID("##v")));
    ImGui::SetNextItemWidth(comboW);
    const bool rt = isRayTracing(k);
    static std::string rtBlocked; // static: app.help keeps a pointer to it
    if (rt)
        rtBlocked = rayTracingBlocked(app.settings, app.vulkanKnown, app.vulkan.available ? app.vulkan.rayTracingReason : app.vulkan.reason);
    const bool fg = k == "graphics.frame_generation"; // greyed and explained the same way
    if (fg)
        rtBlocked = frameGenerationBlocked(app.settings, app.vulkanKnown, app.vulkan.available ? app.vulkan.frameGenerationReason : app.vulkan.reason);
    const bool rtOff = (rt || fg) && !rtBlocked.empty();
    ImGui::BeginDisabled(borderless || hdrOff || rtOff);
    if (ui::beginCombo("##v", borderless ? "Desktop resolution" : rtOff ? "Off (unavailable)" : o.choices[static_cast<size_t>(v)]))
    {
        for (int c = 0; c < count; ++c)
        {
            if (!o.choices[static_cast<size_t>(c)])
                continue;
            const bool sel = c == v;
            if (ui::choice(o.choices[static_cast<size_t>(c)], sel) && c != v)
            {
                app.settings.set(key, c);
                app.saveSettings();
            }
            if (sel)
                ImGui::SetItemDefaultFocus();
        }
        ui::endCombo();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused())
        app.help = o.help;
    // What the three ray tracing rows have to say is the same: once, under the last of them.
    const bool lastRt = k == mokaddon::kRayTracing[2];
    const bool anyRt = std::any_of(std::begin(mokaddon::kRayTracing), std::end(mokaddon::kRayTracing), [&](const char *r) { return app.settings.get(r) != 0; });
    if (const std::string note = rt && !lastRt ? std::string() : rtOff ? rtBlocked : rt && anyRt ? rayTracingNote(app.settings) : fg && v ? frameGenerationNote(app.settings) : std::string(); !note.empty())
    {
        ImGui::SetCursorPosX(labelW);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(rtOff ? kDim : kAccent, "%s", note.c_str());
        ImGui::PopTextWrapPos();
    }
    if (choiceExperimental(key, v))
    {
        ImGui::SetCursorPosX(labelW);
        ImGui::TextColored(kAccent, "Experimental.");
    }
    ImGui::PopID();
}

void presetRow(App &app, float labelW, float comboW)
{
    if (!mokpreset::shown(app.settings.addons))
        return;
    static const char *const help[mokpreset::kPresetCount] = {
        "Picks the graphics settings and the frame rate for this PC: its graphics card, the card's memory and the monitor. Looks again at every start.",
        "The PS2's own resolution, for weak graphics cards. The frame rate stays as it is.",
        "Render resolution 2x, smooth edges and clear textures, for most graphics cards. The frame rate stays as it is.",
        "Render resolution 3x and the clearest textures, for good graphics cards. The frame rate stays as it is.",
        "Render resolution 4x and the clearest textures, for fast graphics cards. The frame rate stays as it is.",
        "Your own mix of the settings below. Choosing another preset replaces them."};
    const int v = app.settings.preset;
    ImGui::PushID(mokpreset::kPresetKey);
    labelCell("Graphics preset", labelW, ui::lit(ImGui::GetID("##v")));
    ImGui::SetNextItemWidth(comboW);
    if (ui::beginCombo("##v", mokpreset::kNames[v]))
    {
        const int count = mokpreset::customOffered(v, app.settings.presetMemory) ? mokpreset::kPresetCount : mokpreset::kCustom;
        for (int c = 0; c < count; ++c)
        {
            if (ui::choice(mokpreset::kNames[c], c == v) && c != v)
            {
                app.choosePreset(c);
                app.saveSettings();
            }
            if (ImGui::IsItemHovered() || ImGui::IsItemFocused())
                app.help = help[c];
            if (c == v)
                ImGui::SetItemDefaultFocus();
        }
        ui::endCombo();
    }
    helpOnFocus(app, help[v]);
    if (app.settings.preset == mokpreset::kAutomatic)
    {
        ImGui::SetCursorPosX(labelW);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kAccent, "%s", mokpreset::decide(app.settings.withSettings(app.presetPc)).reason.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::PopID();
}

void pageResetButton(App &app, int gamePage, const char *label, const char *help)
{
    ImGui::Spacing();
    if (ui::button(label))
    {
        app.settings.resetPage(gamePage);
        app.saveSettings();
    }
    helpOnFocus(app, help);
}

std::string sentenceCase(const char *s)
{
    std::string r = s;
    for (size_t i = 1; i < r.size(); ++i)
        r[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(r[i])));
    if (const size_t p = r.find("L2 r2"); p != std::string::npos)
        r.replace(p, 5, "L2 R2");
    return r;
}

void drawControlsTab(App &app, float labelW, float comboW)
{
    const float em = ImGui::GetFontSize();
    ctl::State &st = app.settings.controls;

    headingText("BUTTONS AND KEYS");
    ImGui::PushTextWrapPos(0.0f);
    if (app.capture.active)
    {
        const double left = kCaptureSeconds -
                            std::chrono::duration<double>(std::chrono::steady_clock::now() - app.capture.start).count();
        ImGui::TextColored(kAccent, "%s: %s  %.0f s", ctl::action(app.capture.action).label, app.bindMessage.c_str(),
                           left > 0 ? left : 0.0);
    }
    else if (!app.bindMessage.empty())
        ImGui::TextColored(kGood, "%s", app.bindMessage.c_str());
    else
        ImGui::TextColored(kDim, "Choose a cell, then press the new key or button. Each input holds two keys.");
    ImGui::PopTextWrapPos();
    if (app.capture.active)
    {
        ImGui::SameLine();
        if (ui::smallButton("Cancel"))
            app.endCapture("Not changed.");
    }

    if (ImGui::BeginTable("bind", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH))
    {
        ImGui::TableSetupColumn("PS2 input", ImGuiTableColumnFlags_WidthFixed, em * 9.5f);
        ImGui::TableSetupColumn("Keyboard", ImGuiTableColumnFlags_WidthStretch, 1.3f);
        ImGui::TableSetupColumn("##kc", ImGuiTableColumnFlags_WidthFixed, em * 4.0f);
        ImGui::TableSetupColumn("Controller", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("##pc", ImGuiTableColumnFlags_WidthFixed, em * 5.0f);
        ImGui::TableHeadersRow();
        for (int a = 0; a < ctl::kActionCount; ++a)
        {
            const ctl::ActionDef &d = ctl::action(a);
            const bool cap = app.capture.active && app.capture.action == a;
            ImGui::PushID(a);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(d.label);

            ImGui::TableNextColumn();
            // "###" keeps the id, and so the focus, when the text changes.
            std::string text = (cap && app.capture.keyboard ? std::string("Press a key...") : ctl::keysShown(st.keys[a])) + "###key";
            if (ui::button(text.c_str(), ImVec2(-FLT_MIN, 0)))
                app.beginCapture(true, a);
            helpOnFocus(app, d.menuNeeded ? "Add a key. The menus need this input, so it cannot be left without one."
                             : a == ctl::kActWalk ? "Add a key. While it is held, stick keys only tilt part way (walk tilt)."
                                                  : "Add a key. The newest two keys are kept.");
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(d.menuNeeded);
            if (ui::button("Clear", ImVec2(-FLT_MIN, 0)))
                app.applyBinding(ctl::clearBinding(st, a, true, app.psNames()));
            ImGui::EndDisabled();

            ImGui::TableNextColumn();
            text = std::string(cap && !app.capture.keyboard ? "Press a button..." : ctl::padShown(st.pad[a], app.psNames())) + "###pad";
            if (ui::button(text.c_str(), ImVec2(-FLT_MIN, 0)))
                app.beginCapture(false, a);
            helpOnFocus(app, "Set the controller button. A button already in use is swapped. Sticks always work as sticks.");
            ImGui::TableNextColumn();
            if (ui::button("Default", ImVec2(-FLT_MIN, 0)))
                app.applyBinding(ctl::clearBinding(st, a, false, app.psNames()));
            helpOnFocus(app, "Put this input's default controller button back.");
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ui::button("Reset all keys"))
    {
        st.defaultsKeys();
        app.saveSettings();
        app.bindMessage = "Every key is back to its default.";
    }
    ImGui::SameLine();
    if (ui::button("Reset all controller buttons"))
    {
        st.defaultsPad();
        app.saveSettings();
        app.bindMessage = "Every controller button is back to its default.";
    }

    headingText("STICKS AND CONTROLLER");
    for (int o = 0; o < ctl::kOptCount; ++o)
    {
        const ctl::OptionDef &d = ctl::option(o);
        if (!app.settings.addons.shows((std::string("controls.") + d.ini).c_str()))
            continue;
        ImGui::PushID(1000 + o);
        const std::string label = sentenceCase(d.label);
        labelCell(label.c_str(), labelW, ui::lit(ImGui::GetID("##o")));
        ImGui::SetNextItemWidth(comboW);
        if (ui::beginCombo("##o", ctl::optionText(o, st.opt[o]).c_str()))
        {
            for (int v : d.values)
            {
                const bool sel = v == st.opt[o];
                if (ui::choice(ctl::optionText(o, v).c_str(), sel) && !sel)
                {
                    st.opt[o] = v;
                    app.saveSettings();
                }
                if (sel)
                    ImGui::SetItemDefaultFocus();
            }
            ui::endCombo();
        }
        helpOnFocus(app, d.help);
        if (o == ctl::kOptGamepad)
        {
            std::string found;
            for (int i = 0; i < 4; ++i)
                if (app.pads.connected[i])
                    found += (found.empty() ? "" : ", ") + std::to_string(i + 1);
            ImGui::SameLine();
            ImGui::TextColored(kDim, "%s", found.empty() ? "none connected" : ("connected: " + found).c_str());
        }
        ImGui::PopID();
    }
    if (ui::button("Reset stick and controller options"))
    {
        st.defaultsOptions();
        app.saveSettings();
    }
}

void openFolder(const fs::path &dir)
{
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (fs::is_directory(dir, ec))
        ShellExecuteW(nullptr, L"explore", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void drawAdvancedTab(App &app, float labelW)
{
    const float em = ImGui::GetFontSize();
    headingText("RENDERER");
    labelCell("Draws with", labelW);
    const int used = mokrenderer::effective(app.settings.wanted(), app.settings.built);
    bool first = true;
    for (const int i : {static_cast<int>(mokrenderer::kVulkan), static_cast<int>(mokrenderer::kD3D11)})
    {
        if (!(app.settings.built & mokrenderer::bit(i)))
            continue;
        if (!first)
            ImGui::SameLine(0, em * 2.0f);
        first = false;
        const std::string label = mokrenderer::labelOf(i) + std::string(app.pc.known && mokrenderer::find(app.pc.recommended) == i ? " (recommended)" : "");
        const bool usable = app.vulkanKnown && (i == mokrenderer::kVulkan ? app.vulkan.available : app.pc.usable(i));
        ImGui::BeginDisabled(!usable);
        if (ui::radio(label.c_str(), used == i) && used != i)
        {
            app.settings.renderer = i == mokrenderer::kVulkan ? Renderer::Vulkan : Renderer::OpenGL;
            app.saveSettings();
            app.refreshPrepState();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused())
            app.help = i == mokrenderer::kVulkan ? "The only one with more than 60 pictures a second, frame generation and ray tracing. "
                                                   "So far tested on one graphics card only, an NVIDIA GeForce RTX 3080."
                                                 : "Draws the same picture, up to 60 a second. Shown with OpenGL; pc_settings.ini calls it opengl.";
    }
    if (first)
        ImGui::TextUnformatted("The processor, at the PS2's own resolution");
    ImGui::SetCursorPosX(labelW);
    ImGui::PushTextWrapPos(0.0f);
    if (!app.vulkanKnown)
        ImGui::TextColored(kDim, "Checking what this PC can run...");
    else if (!app.rendererNotice.empty())
        ImGui::TextColored(kAccent, "%s", app.rendererNotice.c_str());
    else if (used >= 0 && (used == mokrenderer::kVulkan ? !app.vulkan.available : !app.pc.usable(used)))
        ImGui::TextColored(kAccent, "%s", used == mokrenderer::kVulkan ? app.vulkan.reason.c_str() : app.pc.renderers[mokrenderer::kD3D11].reason.c_str());
    else if (!app.vulkan.available && (app.settings.built & mokrenderer::bit(mokrenderer::kVulkan)))
        ImGui::TextColored(kDim, "Vulkan unavailable: %s", app.vulkan.reason.c_str());
    else if (used >= 0)
        ImGui::TextColored(kDim, "%s", used == mokrenderer::kVulkan ? ("Graphics card: " + app.vulkan.deviceName).c_str() : app.pc.renderers[mokrenderer::kD3D11].reason.c_str());
    ImGui::PopTextWrapPos();
    ImGui::SetCursorPosX(labelW);
    ImGui::BeginDisabled(!app.kit || app.rendererJobActive || !app.vulkanKnown);
    if (ui::button(app.rendererJobActive ? "Changing..." : "Change renderers..."))
        app.askForRenderers();
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused())
        app.help = app.kit ? "Adds or removes a renderer. Takes seconds, needs no internet, and the game is not built again."
                           : "This copy was not made by the setup: choose the renderers with MOK_RENDERERS when you build it.";
    ImGui::SameLine();
    ImGui::BeginDisabled(!app.vulkanKnown);
    if (ui::button("Check again"))
    {
        app.rendererNotice.clear();
        app.startPcCheck();
    }
    ImGui::EndDisabled();
    helpOnFocus(app, "Asks the graphics drivers again what they can do. Nothing leaves this PC.");

    headingText("SHADERS");
    labelCell("Status", labelW);
    ImGui::PushTextWrapPos(0.0f);
    switch (app.prep)
    {
    case Prep::Unknown: ImGui::TextColored(kDim, "Waiting for the game program."); break;
    case Prep::NotNeeded: ImGui::TextColored(kGood, "Ready"); break;
    case Prep::Needed: ImGui::TextColored(kAccent, "Will be prepared before the game starts (first launch or update)."); break;
    case Prep::Running:
        ui::progress(-1.0f * static_cast<float>(ImGui::GetTime()), ImVec2(em * 12.0f, 0), "Preparing...");
        break;
    case Prep::Ok: ImGui::TextColored(kGood, "Prepared in %.1f s", app.prepSeconds); break;
    case Prep::Failed: ImGui::TextColored(kBad, "Preparing failed: %s", app.prepError.c_str()); break;
    }
    ImGui::PopTextWrapPos();
    if (app.prep != Prep::Running && app.runnerExists())
    {
        ImGui::SetCursorPosX(labelW);
        if (ui::button(app.prep == Prep::Failed ? "Try again" : app.prep == Prep::Needed ? "Prepare now" : "Prepare again"))
            app.startPrep();
        helpOnFocus(app, "Runs the game once in a check mode that compiles the picture shaders, then closes it.");
    }

    headingText("LAUNCHER");
    if (ui::checkbox("Return here when the game closes", &app.cfg.keepOpen))
        app.saveConfig();
    helpOnFocus(app, "Off: the launcher closes when the game starts. It only comes back if the game crashed.");
    if (ui::hasSounds())
    {
        if (ui::checkbox("Menu sounds", &app.cfg.menuSounds))
            app.saveConfig();
        ui::sounds(app.cfg.menuSounds && app.audible);
        helpOnFocus(app, "The game's own menu sounds in this launcher, quietly. They do not change the sound of the game.");
    }
    labelCell("Crash reports", labelW);
    if (ui::button("Open folder##crash"))
        openFolder(app.crashFolder());
    helpOnFocus(app, "If the game crashes or hangs, a report is kept here. Nothing is sent by itself: attach the newest "
                     "folder when you report a problem.");
    ImGui::SameLine();
    if (app.crashCount == 0)
        ImGui::TextColored(kDim, "None");
    else
        ImGui::TextColored(kDim, "%d saved (the newest 10 are kept)", app.crashCount);

    headingText("SETTINGS FILE");
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kDim, "%s", toUtf8(app.cfg.pcSettingsPath()).c_str());
    ImGui::TextColored(kDim, "To reset everything use the button below, or hold Shift while the launcher starts.");
    ImGui::PopTextWrapPos();
}

void drawRendererPopup(App &app)
{
    const float em = ImGui::GetFontSize();
    if (app.openRendererPopup && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        ImGui::OpenPopup("Change renderers");
        app.openRendererPopup = false;
    }
    if (!ui::beginDialog("Change renderers", em * 32.0f))
        return;
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("The game contains only the renderers ticked here. The others stay in the setup's own folder on this PC.");
    if (app.pc.known)
        ImGui::TextColored(kDim, "%s %s", app.pc.reason.c_str(), app.pc.notes.c_str());
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    for (int i = 0; i < mokrenderer::kCount; ++i)
    {
        const mokrenderer::Info &r = mokrenderer::kRenderers[i];
        const bool offered = r.here && (app.kit.available & mokrenderer::bit(i));
        const PcCheck::One &one = app.pc.renderers[static_cast<size_t>(i)];
        bool on = (app.rendererTicked & mokrenderer::bit(i)) != 0;
        // One that is installed can always be taken out.
        ImGui::BeginDisabled(!offered || (!app.pc.usable(i) && !on));
        const std::string label = r.label + std::string(app.pc.known && app.pc.recommended == r.id ? " (recommended)" : "");
        if (ui::checkbox(label.c_str(), &on))
            app.rendererTicked ^= mokrenderer::bit(i);
        ImGui::EndDisabled();
        ImGui::Indent(ImGui::GetFrameHeightWithSpacing());
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kDim, "%s", !r.here ? "Not available in this version." : app.pc.known ? one.reason.c_str() : "This PC could not be checked.");
        ImGui::PopTextWrapPos();
        ImGui::Unindent(ImGui::GetFrameHeightWithSpacing());
    }
    if (app.rendererTicked == 0u)
        ImGui::TextColored(kAccent, "With none ticked the processor draws, at the PS2's own resolution.");
    ImGui::Spacing();
    if (ui::button("Cancel", ImVec2(em * 7.0f, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
        ImGui::CloseCurrentPopup();
    ImGui::SameLine();
    ImGui::BeginDisabled(app.rendererTicked == app.settings.built);
    if (ui::button("Change", ImVec2(em * 7.0f, 0)))
    {
        app.changeRenderers(app.rendererTicked);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndDisabled();
    ui::endDialog();
}

// Which modern options there are at all (mok_addons.h). The installer has the same list.
void drawAddonsTab(App &app)
{
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kDim, "Tick what you want. What is not ticked is switched off and hidden here and in the game. "
                             "With nothing ticked the game looks and plays like the original.");
    ImGui::PopTextWrapPos();
    mokaddon::State wanted = app.settings.addons;
    for (const mokaddon::Addon &a : mokaddon::kAddons)
        wanted.ticked[static_cast<size_t>(mokaddon::indexOf(a.id))] = app.settings.addons.on(a.id);
    // Without Vulkan these do nothing: greyed. Their ticks stay, for when it is added.
    const bool noVulkan = !(app.settings.built & mokrenderer::bit(mokrenderer::kVulkan));
    bool changed = false;
    for (const auto &[label, on] : {std::pair("Tick all", true), std::pair("Untick all", false)})
    {
        if (ui::button(label))
        {
            for (const mokaddon::Addon &a : mokaddon::kAddons)
                if (!(noVulkan && a.vulkan))
                    wanted.set(a.id, on);
            changed = true;
        }
        helpOnFocus(app, "Your own values are kept and are back when you tick an add-on again.");
        ImGui::SameLine();
    }
    ImGui::NewLine();
    const char *group = "";
    for (const mokaddon::Addon &a : mokaddon::kAddons)
    {
        if (std::strcmp(group, a.group) != 0)
        {
            group = a.group;
            std::string head = group;
            std::transform(head.begin(), head.end(), head.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
            headingText(head.c_str());
        }
        bool on = wanted.ticked[static_cast<size_t>(mokaddon::indexOf(a.id))];
        const bool off = noVulkan && a.vulkan;
        ImGui::BeginDisabled(off);
        if (ui::checkbox(a.label, &on))
        {
            wanted.set(a.id, on);
            changed = true;
        }
        ImGui::EndDisabled();
        helpOnFocus(app, a.needs[0] ? "Works only together with higher resolution, which is ticked with it." : a.text);
        ImGui::Indent(ImGui::GetFrameHeightWithSpacing());
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kDim, "%s", off ? "Needs the Vulkan renderer, which is not installed (Advanced tab, Change renderers)." : a.text);
        ImGui::PopTextWrapPos();
        ImGui::Unindent(ImGui::GetFrameHeightWithSpacing());
    }
    if (changed)
        app.changeAddons(wanted);
}

void drawModsTab(App &app)
{
    const float em = ImGui::GetFontSize();
    headingText("MODS");
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kAccent, "Not used by the game yet: the game cannot replace its files, so nothing here changes it.");
    ImGui::TextColored(kDim, "Folders and .zip / .pak files in the mods folder are listed. What you turn on and the order "
                             "(top wins) are saved for when the game supports them.");
    ImGui::PopTextWrapPos();
    if (ui::button("Open mods folder"))
        openFolder(app.cfg.modsDir());
    helpOnFocus(app, "Creates the folder if it is not there yet.");
    ImGui::SameLine();
    if (ui::button("Rescan"))
        app.mods = scanMods(app.cfg.modsDir());
    helpOnFocus(app, "Look for added or removed mods.");
    if (app.mods.empty())
    {
        ImGui::TextColored(kDim, "No mods found.");
        return;
    }
    if (ImGui::BeginTable("mods", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH))
    {
        ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, em * 2.0f);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthFixed, em * 5.0f);
        ImGui::TableSetupColumn("Order", ImGuiTableColumnFlags_WidthFixed, em * 7.0f);
        ImGui::TableHeadersRow();
        size_t moveIndex = 0;
        int moveDelta = 0;
        for (size_t i = 0; i < app.mods.size(); ++i)
        {
            ModEntry &m = app.mods[i];
            ImGui::PushID(m.name.c_str());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (ui::checkbox("##on", &m.enabled))
                app.saveModList();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(m.name.c_str());
            ImGui::TableNextColumn();
            if (!m.present)
                ImGui::TextColored(kBad, "Missing");
            else
                ImGui::TextColored(kDim, "%s", m.folder ? "Folder" : "Archive");
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(i == 0);
            if (ui::button("Up"))
                moveIndex = i, moveDelta = -1;
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(i + 1 == app.mods.size());
            if (ui::button("Down"))
                moveIndex = i, moveDelta = 1;
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
        if (moveDelta && moveMod(app.mods, moveIndex, moveDelta))
            app.saveModList();
    }
}

void drawUpdatesTab(App &app, float labelW)
{
    headingText("UPDATES");
    labelCell("Installed version", labelW);
    ImGui::TextUnformatted(installedVersion(app.cfg.runnerExe).c_str());
    if (ui::checkbox("Check for updates when the launcher starts", &app.cfg.checkUpdates))
        app.saveConfig();
    helpOnFocus(app, "Off by default. Asks GitHub for the project's release list; nothing is downloaded until you choose it.");
    ImGui::BeginDisabled(app.updateJob.active());
    if (ui::button("Check now"))
        app.checkForUpdates();
    ImGui::EndDisabled();
    helpOnFocus(app, "Asks GitHub for the project's release list. No personal data is sent; nothing is downloaded until you choose it.");
    ImGui::SameLine();
    if (ui::button("Open releases page"))
        ShellExecuteW(nullptr, L"open", fromUtf8(kReleasesPage).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    helpOnFocus(app, "Opens the project's releases in your web browser.");
    ImGui::PushTextWrapPos(0.0f);
    if (!app.updateNote.empty())
        ImGui::TextColored(app.updateGood ? kGood : kBad, "%s", app.updateNote.c_str());
    const UpdateResult &u = app.update;
    if (app.updateJob.active())
        ImGui::TextColored(kDim, "Checking...");
    else if (!app.updateKnown)
        ImGui::TextColored(kDim, "Not checked.");
    else if (!u.ok)
        ImGui::TextColored(kBad, "%s", u.error.c_str());
    else if (u.none)
        ImGui::TextColored(kDim, "No releases have been published yet.");
    else
    {
        if (u.available)
            ImGui::TextColored(kAccent, "Version %s is available%s.", u.release.tag.c_str(),
                               u.release.prerelease ? " (pre-release)" : "");
        else
            ImGui::TextColored(kGood, "You are up to date. Newest release: %s", u.release.tag.c_str());
        ReleaseFile file;
        std::string why;
        const fs::path install = app.installFolder();
        if (u.available && install.empty())
            ImGui::TextUnformatted("This copy was not made by the setup, so it cannot be updated from here.");
        else if (u.available && !findSetup(u.release, file, why))
            ImGui::TextUnformatted((why + " Get it from the release page.").c_str());
        else if (u.available && app.download.active())
        {
            ImGui::ProgressBar(app.download.part(), ImVec2(ImGui::GetFontSize() * 18.0f, 0));
            ImGui::SameLine();
            if (ui::button("Stop"))
                app.download.cancel();
        }
        else if (u.available)
        {
            if (ui::button("Download and install"))
                app.askUpdate = true;
            helpOnFocus(app, "Downloads the setup from the release page, checks it, and starts it. You are asked first.");
            ImGui::SameLine();
        }
        if (u.available && ui::button("Open this release"))
            ShellExecuteW(nullptr, L"open", fromUtf8(u.release.url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        headingText("RELEASE NOTES");
        if (!u.release.name.empty())
            ImGui::TextUnformatted(u.release.name.c_str());
        ImGui::TextUnformatted(u.release.notes.empty() ? "(none)" : u.release.notes.c_str());
    }
    ImGui::PopTextWrapPos();
}

// Before the download, and after an update that was cut off.
void drawUpdatePopups(App &app)
{
    const float em = ImGui::GetFontSize();
    const auto buttons = [&](const char *yes, const char *no) {
        ImGui::Spacing();
        const bool appearing = ImGui::IsWindowAppearing();
        if (appearing)
            ImGui::SetKeyboardFocusHere(1); // "no" is lit first
        const bool go = ui::button(yes, ImVec2(em * 12.0f, 0));
        ImGui::SameLine();
        if (ui::button(no, ImVec2(em * 7.0f, 0)) || go || ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
            ImGui::CloseCurrentPopup();
        return go;
    };
    const auto free = [&] { return !app.openCrashPopup && !app.openResetPopup && !app.openPrepPopup && !app.wizard.openRequest && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId); };
    if (app.askUpdate && free())
        ImGui::OpenPopup("Install the new version?"), app.askUpdate = false;
    if (ui::beginDialog("Install the new version?", em * 32.0f))
    {
        ReleaseFile file;
        std::string why;
        const bool there = findSetup(app.update.release, file, why);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::Text("Version %s, %.0f MB from this project's GitHub page.", app.update.release.tag.c_str(), static_cast<double>(file.size) / 1048576.0);
        ImGui::Spacing();
        ImGui::TextUnformatted("The file is only used when its SHA-256 is the one GitHub states. Then this launcher closes and the setup opens; it builds the game again from "
                               "your disc image if the new version needs that, which takes some minutes.");
        ImGui::Spacing();
        ImGui::TextUnformatted("The installed version is copied first and comes back if the setup does not finish. Saves and settings stay.");
        ImGui::PopTextWrapPos();
        if (buttons("Download and install", "Not now") && there)
            app.updateNote.clear(), app.download.start(file, updateFolder(app.installFolder()));
        ui::endDialog();
    }
    if (app.askOldBack && free())
        ImGui::OpenPopup("The last update was cut off"), app.askOldBack = false;
    if (ui::beginDialog("The last update was cut off", em * 32.0f))
    {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted("The version from before is still there as a copy. Put it back, or run the setup again to finish the update. "
                               "Saves and settings are not touched.");
        ImGui::PopTextWrapPos();
        std::string error;
        if (buttons("Put the old version back", "Not now"))
            startPuttingBack(app.installFolder(), error) ? void(app.quit = true) : app.setStatus(error, true);
        ui::endDialog();
    }
}

// After a crash or hang: where the report is and what to do with it. Waits while another pop-up is open.
void drawCrashPopup(App &app)
{
    constexpr const char *kTitle = "Something went wrong";
    const float em = ImGui::GetFontSize();
    if (app.openCrashPopup && !app.openResetPopup && !app.openPrepPopup && !app.wizard.openRequest &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        ImGui::OpenPopup(kTitle);
        app.openCrashPopup = false;
    }
    if (!ui::beginDialog(kTitle, em * 37.0f))
        return;
    const bool newPage = ImGui::IsWindowAppearing() || app.crashPage != static_cast<int>(app.crashSend);
    app.crashPage = app.crashSend;
    if (app.crashSend)
    {
        bool shortened = false;
        std::string text = issueText(app.crash, &shortened);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kAccent, "Report on GitHub");
        ImGui::TextUnformatted("Your browser opens GitHub with exactly this text filled in. Nothing is posted until you press the button there, "
                               "and you need a GitHub account. Everyone can read it. Please add what you were doing.");
        ImGui::PopTextWrapPos();
        ImGui::InputTextMultiline("##issue", text.data(), text.size() + 1, ImVec2(-FLT_MIN, em * 12.0f), ImGuiInputTextFlags_ReadOnly);
        if (shortened)
            ImGui::TextWrapped("A link holds only this much. \"Open GitHub\" also copies the whole text, cleaned the same way: paste it in the browser with Ctrl+V if you like.");
        if (app.crashNoBrowser)
            ImGui::TextWrapped("The browser did not open. \"Copy summary\" on the page before copies the text.");
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kDim, "The file crash.dmp is not sent. Do not post it: it can hold private data.");
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (newPage)
            ImGui::SetKeyboardFocusHere();
        if (ui::button("Open GitHub", ImVec2(em * 11.0f, 0)))
        {
            if (shortened)
                ImGui::SetClipboardText(cleanSummary(app.crash).c_str());
            const auto opened = !app.audible ? INT_PTR(33) : reinterpret_cast<INT_PTR>( // hidden test windows open nothing
                ShellExecuteW(nullptr, L"open", fromUtf8(issueUrl(app.crash)).c_str(), nullptr, nullptr, SW_SHOWNORMAL));
            app.crashNoBrowser = opened <= 32;
            app.crashSend = app.crashNoBrowser;
        }
        ImGui::SameLine();
        if (ui::button("Back", ImVec2(em * 7.0f, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
            app.crashSend = false;
        ui::endDialog();
        return;
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kAccent, "%s", crashHeading(app.crash).c_str());
    ImGui::TextColored(kDim, "%s", app.crash.what.c_str());
    ImGui::Spacing();
    ImGui::TextUnformatted("A report was saved on this PC. Nothing was sent. To get help, report it on GitHub: you see the text first. "
                           "The report folder holds more: report.txt and usually crash.dmp, with details of the error, this PC's hardware "
                           "and the game's settings. The names of your Windows account and of this PC are taken out.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    if (newPage)
        ImGui::SetKeyboardFocusHere();
    if (ui::button("Report on GitHub", ImVec2(em * 10.0f, 0)))
        app.crashSend = true;
    ImGui::SameLine();
    if (ui::button("Open folder", ImVec2(em * 7.5f, 0)))
        app.audible ? openFolder(app.crash.folder) : void();
    ImGui::SameLine();
    if (ui::button(app.crashCopied ? "Copied" : "Copy summary", ImVec2(em * 8.5f, 0)))
    {
        ImGui::SetClipboardText(cleanSummary(app.crash).c_str());
        app.crashCopied = true;
    }
    ImGui::SameLine();
    if (ui::button("Close", ImVec2(em * 5.5f, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
        ImGui::CloseCurrentPopup();
    ui::endDialog();
}

void drawWizard(App &app)
{
    Wizard &w = app.wizard;
    const float em = ImGui::GetFontSize();
    if (w.openRequest && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        ImGui::OpenPopup("Set up your game");
        w.openRequest = false;
    }
    w.open = ui::beginDialog("Set up your game", em * 32.0f);
    if (!w.open)
        return;
    const ImVec2 button(em * 11.0f, 0);
    const bool back = ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight);
    ImGui::PushTextWrapPos(0.0f);
    if (w.job.active())
    {
        ImGui::TextUnformatted("Checking your disc image. It is only read.");
        ImGui::TextColored(kDim, "%s", toUtf8(w.iso).c_str());
        ImGui::Spacing();
        ui::progress(w.job.fraction(), ImVec2(-FLT_MIN, em * 1.4f));
        ImGui::Spacing();
        if (ui::button("Cancel", button) || back)
            w.job.cancel();
    }
    else if (w.hasResult && w.result.status == DiscStatus::Ok)
    {
        ImGui::TextColored(kGood, "Your disc image is verified and the game is set up.");
        ImGui::Spacing();
        if (ui::button("Done", button) || back)
            ImGui::CloseCurrentPopup();
        ImGui::SetItemDefaultFocus();
    }
    else
    {
        const bool other = w.hasResult && w.result.status == DiscStatus::OtherImage;
        if (other)
            ImGui::TextColored(kAccent, "%s", w.result.message.c_str());
        else if (w.hasResult)
            ImGui::TextColored(kBad, "%s", w.result.message.c_str());
        else
            ImGui::TextUnformatted("Choose your own disc image of The Mark of Kri (USA, SCUS-97140) as an .iso file. "
                                   "The launcher checks it and copies the game program from it into the game folder. "
                                   "Nothing is uploaded.");
        ImGui::Spacing();
        if (other)
        {
            if (ui::button("Use this image", button))
            {
                app.acceptDisc();
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
        }
        if (ui::button(w.hasResult ? "Choose another..." : "Choose disc image...", button))
            app.chooseDisc();
        ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ui::button("Later", button) || back)
            ImGui::CloseCurrentPopup();
    }
    ImGui::PopTextWrapPos();
    ui::endDialog();
}

// Draws the whole launcher. Returns nothing; actions are flagged on app.
void drawUi(App &app)
{
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    if (ui::on()) // in a large window a column in the middle, as the game's menus are
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(std::max(ImGui::GetStyle().WindowPadding.x, (vp->WorkSize.x - ImGui::GetFontSize() * 58.0f) * 0.5f), ImGui::GetFontSize() * 0.7f));
    ImGui::Begin("##launcher", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    if (ui::on())
        ImGui::PopStyleVar();
    const float em = ImGui::GetFontSize();
    app.help = nullptr;
    drawBackground(vp->WorkPos, vp->WorkSize, em);

    // Title.
    drawTitle("PC port launcher  -  alpha");

    const float labelW = em * 12.0f, leftW = ImGui::GetCursorPosX() - ImGui::GetStyle().WindowPadding.x; // free place beside the column
    const float rowW = ImGui::GetContentRegionAvail().x;

    // ---- Game ----
    headingText("GAME");
    labelCell("Disc image", labelW + leftW);
    {
        std::string iso = app.cfg.isoPath.empty() ? std::string() : toUtf8(app.cfg.isoPath);
        const float browseW = em * 6.5f;
        ImGui::SetNextItemWidth(rowW - labelW - browseW - ImGui::GetStyle().ItemSpacing.x);
        std::vector<char> buf(iso.begin(), iso.end());
        buf.push_back('\0');
        ImGui::InputTextWithHint("##iso", "Choose your Mark of Kri disc image (.iso)", buf.data(), buf.size(),
                                 ImGuiInputTextFlags_ReadOnly);
        helpOnFocus(app, "Your own copy of Mark of Kri (USA, SCUS-97140) as a disc image. The path is remembered.");
        ImGui::SameLine();
        if (ui::button("Browse...", ImVec2(browseW, 0)))
        {
            app.setStatus("", false);
            app.chooseDisc();
        }
        helpOnFocus(app, "Pick the disc image file. It is checked and the game program is copied from it.");
    }
    ImGui::SetCursorPosX(labelW + leftW);
    if (app.cfg.isoPath.empty())
        ImGui::TextColored(kDim, "No disc image chosen yet.");
    else if (app.isoExists())
        ImGui::TextColored(kGood, "Found  (%s)", fileSizeText(app.cfg.isoPath).c_str());
    else
        ImGui::TextColored(kBad, "This file is missing. Choose the disc image again.");
    if (!app.gameFilesReady())
    {
        ImGui::SameLine();
        if (ui::smallButton("Set up..."))
        {
            app.wizard.hasResult = false;
            app.wizard.openRequest = true;
        }
        helpOnFocus(app, "Check your disc image and copy the game program from it.");
    }
    if (!app.runnerExists())
    {
        ImGui::SetCursorPosX(labelW + leftW);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kBad, "Game program not found: %s", toUtf8(app.cfg.runnerExe).c_str());
        ImGui::PopTextWrapPos();
    }

    // ---- Tabs ----
    const float bottomH = em * 8.6f;
    const float comboW = std::min(rowW - labelW - em, em * 20.0f);
    const float graphicsW = std::min(rowW * 0.5f, std::max(labelW, ImGui::CalcTextSize(displayOptions()[static_cast<size_t>(optionIndexOf("graphics.frame_generation"))].label).x + em)); // the longest label
    static const char *tabs[] = {"Display", "Graphics", "HDR", "Audio", "Controls", "Add-ons", "Advanced", "Mods", "Updates"};
    constexpr int tabCount = 9;
    const auto tabHidden = [&](int t) { return t == 2 && !app.settings.addons.shows("graphics.hdr"); };
    if (app.selectTab >= 0 && tabHidden(app.selectTab))
        app.selectTab = 1;
    const auto stepTab = [&](int step) {
        app.selectTab = (app.currentTab + step + tabCount) % tabCount;
        if (tabHidden(app.selectTab))
            app.selectTab = (app.selectTab + step + tabCount) % tabCount;
    };
    int shown = -1;
    // LB / RB switch tabs.
    if (!app.capture.active && !app.capture.suppress && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false))
            stepTab(-1);
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false))
            stepTab(1);
    }
    // Every name in full: first the tabs get narrower, then, in a small window, their letters smaller.
    float namesW = 0.0f, gapsW = 0.0f;
    ImGui::PushFont(g_gameFont, 0.0f);
    for (int t = 0; t < tabCount; ++t)
        if (!tabHidden(t))
        {
            namesW += ImGui::CalcTextSize(tabs[t]).x;
            gapsW += ImGui::GetStyle().ItemInnerSpacing.x + 2.0f;
        }
    ImGui::PopFont();
    const float tabsN = gapsW / (ImGui::GetStyle().ItemInnerSpacing.x + 2.0f), roomW = ImGui::GetContentRegionAvail().x - gapsW;
    const ImVec2 tabPadding(std::clamp((roomW - namesW) / (2.0f * tabsN), em * 0.2f, ImGui::GetStyle().FramePadding.x), ImGui::GetStyle().FramePadding.y);
    const float tabFont = ImGui::GetStyle().FontSizeBase * std::clamp((roomW - 2.0f * tabsN * tabPadding.x) / namesW * 0.97f, 0.5f, 1.0f);
    ImGui::PushFont(g_gameFont, tabFont);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, tabPadding);
    const bool tabBar = ImGui::BeginTabBar("tabs");
    ImGui::PopStyleVar();
    ImGui::PopFont();
    if (tabBar)
    {
        for (int t = 0; t < tabCount; ++t)
        {
            if (tabHidden(t))
                continue;
            const ImGuiTabItemFlags flags = app.selectTab == t ? ImGuiTabItemFlags_SetSelected : 0;
            ImGui::PushFont(g_gameFont, tabFont);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, tabPadding);
            const bool open = ui::beginTab(tabs[t], flags);
            ImGui::PopStyleVar();
            ImGui::PopFont();
            if (open)
            {
                shown = t;
                ImGui::PushID(t);
                ImGui::BeginChild("page", ImVec2(0, std::max(em * 6.0f, ImGui::GetContentRegionAvail().y - bottomH)),
                                  ImGuiChildFlags_NavFlattened);
                switch (t)
                {
                case 0:
                    for (const char *k : {"display.window_mode", "display.resolution", "display.aspect", "display.vsync",
                                          "display.monitor", "display.movies", "display.hud", "fps_counter"})
                        optionRow(app, k, labelW, comboW);
                    pageResetButton(app, kDisplayPage, "Reset display settings", "Every option on this tab back to its default.");
                    break;
                case 1:
                    presetRow(app, graphicsW, std::min(comboW, rowW - graphicsW - em));
                    for (const char *k : {"display.filter", "graphics.render_res", "graphics.auto_res", "graphics.aa", "graphics.sharpen",
                                          "graphics.aniso", "graphics.frame_rate", "graphics.frame_generation",
                                          "graphics.rt_occlusion", "graphics.rt_shadows", "graphics.rt_reflections"})
                        optionRow(app, k, graphicsW, std::min(comboW, rowW - graphicsW - em));
                    pageResetButton(app, kGraphicsPage, tabHidden(2) ? "Reset graphics settings" : "Reset graphics and HDR settings",
                                    "The graphics settings back to their defaults, as the game's Graphics page does.");
                    if (!app.settings.addons.shows("graphics.auto_res"))
                        break;
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(kDim, "On integrated or small GPUs the game limits render resolution and supersampling.");
                    ImGui::PopTextWrapPos();
                    break;
                case 2:
                    for (const char *k : {"graphics.hdr", "graphics.hdr_peak", "graphics.hdr_paper", "graphics.hdr_gamma"})
                        optionRow(app, k, labelW, comboW);
                    ImGui::SetCursorPosX(labelW);
                    if (app.hdrState == 1)
                        ImGui::TextColored(kGood, "Windows HDR is on");
                    else if (app.hdrState == 0)
                        ImGui::TextColored(kDim, "Windows HDR is off");
                    pageResetButton(app, kGraphicsPage, "Reset graphics and HDR settings",
                                    "Graphics and HDR tabs back to their defaults, as the game's Graphics page does.");
                    break;
                case 3:
                    for (const char *k : {"audio.master", "audio.movies", "audio.background"})
                        optionRow(app, k, labelW, comboW);
                    pageResetButton(app, kAudioPage, "Reset audio settings", "Every option on this tab back to its default.");
                    break;
                case 4: drawControlsTab(app, labelW, comboW); break;
                case 5: drawAddonsTab(app); break;
                case 6: drawAdvancedTab(app, labelW); break;
                case 7: drawModsTab(app); break;
                default: drawUpdatesTab(app, labelW); break;
                }
                ImGui::EndChild();
                ImGui::PopID();
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
    }
    if (shown >= 0)
    {
        if (shown == 7 && app.currentTab != 7)
            app.mods = scanMods(app.cfg.modsDir());
        if (app.selectTab < 0 || app.selectTab == shown)
        {
            app.currentTab = shown;
            app.selectTab = -1;
        }
    }
    if (app.capture.active && app.currentTab != 4)
        app.endCapture("Not changed.");

    // ---- Help + status ----
    ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), ImGui::GetWindowHeight() - bottomH));
    ImGui::Separator();
    const float textTop = ImGui::GetCursorPosY();
    ImGui::PushTextWrapPos(0.0f);
    if (app.help)
        ImGui::TextColored(kDim, "%s", app.help);
    else if (!ui::on() || rowW < em * 40.0f) // else the button prompts at the bottom say it
        ImGui::TextColored(kDim, "Arrows or a controller move; Enter or (A) chooses; LB / RB switch tabs.");
    if (!app.statusLine.empty())
        ImGui::TextColored(app.statusIsError ? kBad : kGood, "%s", app.statusLine.c_str());
    else if (app.prep == Prep::Needed)
        ImGui::TextColored(kAccent, "Shaders will be prepared before the game starts.");
    ImGui::PopTextWrapPos();

    // ---- Buttons ----
    const float btnH = em * 2.2f;
    ImGui::SetCursorPosY(std::max(textTop + em * 4.4f, ImGui::GetWindowHeight() - btnH - ImGui::GetStyle().WindowPadding.y));
    if (ui::button("Reset all settings", ImVec2(em * 11.5f, btnH)))
        app.openResetPopup = true;
    helpOnFocus(app, "Every setting back to its default, after a question.");

    const float playW = em * (ui::on() ? 6.5f : 9.0f), quitW = em * (ui::on() ? 4.5f : 6.0f);
    ImGui::SameLine();
    if (ui::on())
    {
        const ImVec2 at = ImGui::GetCursorPos();
        ImGui::SetCursorPosY(at.y + (btnH - em * 1.25f) * 0.5f);
        ui::prompts(ImGui::GetCurrentContext()->NavInputSource == ImGuiInputSource_Gamepad, app.psNames(),
                    ImGui::GetContentRegionAvail().x - playW - quitW - ImGui::GetStyle().ItemSpacing.x * 2.0f);
        ImGui::SetCursorPos(at);
    }
    ImGui::SetCursorPosX(std::max(ImGui::GetCursorPosX(), ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - playW -
                                                              quitW - ImGui::GetStyle().ItemSpacing.x));
    const bool canPlay = app.runnerExists() && app.gameFilesReady() && app.prep != Prep::Running && !app.game.running();
    ImGui::BeginDisabled(!canPlay);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    const float solid = ui::on() ? 0.0f : 1.0f; // in the game's look a word in the mist, like the others
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.09f, 0.33f, 0.70f, solid));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.12f, 0.46f, 0.82f, solid));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.18f, 0.58f, 0.90f, solid));
    ImGui::PushFont(g_gameFont, ImGui::GetStyle().FontSizeBase * (ui::on() ? 1.6f : 1.25f));
    if (ui::button("PLAY", ImVec2(playW, btnH), true))
        app.requestPlay = true;
    ImGui::PopFont();
    ImGui::PopStyleColor(4);
    ImGui::EndDisabled();
    if (app.framesDrawn == 0)
        ImGui::SetItemDefaultFocus(); // Enter / (A) right away starts the game
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused())
        app.help = !app.runnerExists() ? "The game program was not found."
                   : !app.isoExists()  ? "Choose your disc image first."
                   : !app.elfExists()  ? "Set up the game files first."
                                       : "Start the game.";
    ImGui::SameLine();
    if (ui::button("Quit", ImVec2(quitW, btnH)))
        app.quit = true;

    // ---- Popups ----
    drawCrashPopup(app);
    drawUpdatePopups(app);
    drawRendererPopup(app);
    if (app.openResetPopup && !ImGui::IsPopupOpen("Preparing shaders"))
    {
        ImGui::OpenPopup("Reset all settings?");
        app.openResetPopup = false;
    }
    if (ui::beginDialog("Reset all settings?", em * 28.0f))
    {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted("Display, graphics, HDR, renderer and controls go back to their defaults. "
                               "The current file is kept as pc_settings.ini.bak. The disc image stays chosen.");
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (ImGui::IsWindowAppearing())
            ImGui::SetKeyboardFocusHere();
        if (ui::button("Cancel", ImVec2(em * 7.0f, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight))
            ImGui::CloseCurrentPopup();
        ImGui::SameLine();
        if (ui::button("Reset", ImVec2(em * 7.0f, 0)))
        {
            app.resetAll();
            ImGui::CloseCurrentPopup();
        }
        ui::endDialog();
    }

    if (app.openPrepPopup)
    {
        ImGui::OpenPopup("Preparing shaders");
        app.openPrepPopup = false;
    }
    if (ui::beginDialog("Preparing shaders", em * 32.0f))
    {
        ImGui::PushTextWrapPos(0.0f);
        if (app.prep == Prep::Running)
        {
            ImGui::TextUnformatted("First launch or update: the game compiles its picture shaders once. "
                                   "A game window may open briefly.");
            ImGui::Spacing();
            char overlay[64];
            std::snprintf(overlay, sizeof(overlay), "%.0f s", app.prepSeconds);
            ui::progress(-1.0f * static_cast<float>(ImGui::GetTime()), ImVec2(-FLT_MIN, em * 1.4f), overlay);
            ImGui::Spacing();
            if (ui::button("Cancel", ImVec2(em * 7.0f, 0)))
            {
                app.prepProcess.kill();
                app.prepError = "Cancelled.";
                app.playAfterPrep = false;
            }
        }
        else if (app.prep == Prep::Ok)
        {
            ImGui::TextColored(kGood, "Shaders ready (%.1f s).", app.prepSeconds);
            if (app.prepOkShownAt < 0)
                app.prepOkShownAt = ImGui::GetTime();
            if (ui::button("OK", ImVec2(em * 7.0f, 0)) || ImGui::GetTime() - app.prepOkShownAt > 1.2)
            {
                ImGui::CloseCurrentPopup();
                if (app.playAfterPrep)
                    app.requestPlay = true;
            }
            ImGui::SetItemDefaultFocus();
        }
        else
        {
            ImGui::TextColored(kBad, "Preparing the shaders failed.");
            ImGui::TextUnformatted(app.prepError.c_str());
            if (!app.prepLog.empty())
            {
                ImGui::TextColored(kDim, "Game output:");
                ImGui::BeginChild("log", ImVec2(-FLT_MIN, em * 9.0f), ImGuiChildFlags_Borders);
                const size_t start = app.prepLog.size() > 6000 ? app.prepLog.size() - 6000 : 0;
                ImGui::TextUnformatted(app.prepLog.c_str() + start);
                if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
                    ImGui::SetScrollHereY(1.0f);
                ImGui::EndChild();
            }
            ImGui::Spacing();
            if (ui::button("Try again", ImVec2(em * 7.0f, 0)))
                app.startPrep();
            ImGui::SameLine();
            if (app.playAfterPrep && app.gameFilesReady())
            {
                if (ui::button("Play anyway", ImVec2(em * 8.0f, 0)))
                {
                    app.playAfterPrep = false;
                    ImGui::CloseCurrentPopup();
                    if (app.launchGame())
                        app.requestPlay = false, app.gameRunningHidden = true;
                }
                ImGui::SameLine();
            }
            if (ui::button("Close", ImVec2(em * 7.0f, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape))
            {
                app.playAfterPrep = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SetItemDefaultFocus();
        }
        ImGui::PopTextWrapPos();
        ui::endDialog();
    }

    drawWizard(app);

    ImGui::End();
}

// --uitest: drives press-to-bind in the hidden window with posted key messages and a simulated
// controller, and checks that the binding press does not also move or press anything.
int runUiTest(App &app, const fs::path &dir, const fs::path &fakeRunner)
{
    std::string log;
    int failures = 0;
    auto check = [&](bool ok, const char *what) {
        log += std::string(ok ? "PASS  " : "FAIL  ") + what + "\n";
        failures += ok ? 0 : 1;
    };
    auto frame = [&] {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        app.updateInput();
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        ui::frame(true);
        drawUi(app);
        ImGui::Render();
        ++app.framesDrawn;
    };
    auto frames = [&](int n) {
        while (n--)
            frame();
    };
    auto key = [&](bool down, UINT vk) {
        LPARAM lp = 1 | (static_cast<LPARAM>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC)) << 16);
        if (vk == VK_UP || vk == VK_DOWN)
            lp |= static_cast<LPARAM>(1) << 24;
        if (!down)
            lp |= static_cast<LPARAM>(0xC0000000u);
        PostMessageW(app.hwnd, down ? WM_KEYDOWN : WM_KEYUP, vk, lp);
    };
    auto tap = [&](UINT vk) {
        key(true, vk);
        frames(2);
        key(false, vk);
        frames(2);
    };
    auto focus = [] { return ImGui::GetCurrentContext()->NavId; };

    g_fakePad = ctl::kPadNone;
    app.selectTab = 4;
    frames(5);
    tap(VK_UP);
    const ImGuiID start = focus();
    tap(VK_UP);
    check(focus() != start && focus() != 0, "arrow keys move the focus when nothing is being bound");
    const ImGuiID before = focus();
    ctl::State &st = app.settings.controls;

    // Keyboard: bind Down (a navigation key) to L3.
    app.beginCapture(true, ctl::kActL3);
    frames(2);
    key(true, VK_DOWN);
    frames(3);
    check(st.keys[ctl::kActL3][0] == 264 && !app.capture.active, "a key press binds");
    PostMessageW(app.hwnd, WM_KEYDOWN, VK_DOWN, static_cast<LPARAM>(0x41500001u)); // auto-repeat
    frames(3);
    check(focus() == before && app.capture.suppress, "held key (with auto-repeat) does not move the focus");
    key(false, VK_DOWN);
    frames(3);
    check(focus() == before && !app.capture.suppress, "release leaves the focus alone");

    app.beginCapture(true, ctl::kActR3);
    frames(2);
    tap(VK_SPACE);
    check(st.keys[ctl::kActR3][0] == ' ' && !app.capture.active && focus() == before, "Space binds without pressing the button");
    app.beginCapture(true, ctl::kActR3);
    frames(2);
    tap(VK_ESCAPE);
    check(st.keys[ctl::kActR3][0] == ' ' && !app.capture.active && focus() == before, "Esc cancels");

    // Controller: the button that started the capture must be released first.
    g_fakePad = ctl::kPadA;
    app.beginCapture(false, ctl::kActLsUp);
    frames(3);
    check(app.capture.active && st.pad[ctl::kActLsUp] == ctl::kPadNone, "a button still held from before is not bound");
    g_fakePad = ctl::kPadNone;
    frames(2);
    g_fakePad = ctl::kPadLS;
    frames(3);
    check(st.pad[ctl::kActLsUp] == ctl::kPadLS && !app.capture.active && app.capture.suppress,
          "a controller press binds and navigation stays off while held");
    check(!(ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_NavEnableGamepad), "controller navigation off while held");
    g_fakePad = ctl::kPadNone;
    frames(3);
    check(!app.capture.suppress && (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_NavEnableGamepad) && focus() == before,
          "navigation back after release, focus unchanged");

    GameSettings saved;
    IniFile ini;
    loadGameSettings(app.cfg.pcSettingsPath(), saved, ini);
    check(saved.controls.keys[ctl::kActL3][0] == 264 && saved.controls.pad[ctl::kActLsUp] == ctl::kPadLS,
          "bindings saved to pc_settings.ini");

    // The message after a crash waits for other pop-ups and closes with Esc.
    app.crash = {{}, "", "crash", "The game stopped: test", "", true};
    app.openCrashPopup = app.openResetPopup = true;
    frames(3);
    check(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) && app.openCrashPopup, "the crash message waits for the reset question");
    tap(VK_ESCAPE);
    frames(3);
    check(ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) && !app.openCrashPopup, "then it shows");
    tap(VK_ESCAPE);
    frames(2);
    check(!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), "Esc closes it");

    // As after using the mouse: the button is drawn bright, so Enter must work on it at once.
    ImGui::SetNavCursorVisible(false);
    // Its first button: the text is shown before anything opens, and there is a way back. A hidden window opens no browser.
    app.openCrashPopup = true;
    frames(4);
    check(!app.crashSend, "the crash message starts on its first page");
    tap(VK_RETURN);
    frames(2);
    check(app.crashSend, "Report on GitHub shows the text first");
    tap(VK_ESCAPE);
    frames(2);
    check(!app.crashSend && ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), "Esc goes back to the message");
    tap(VK_RETURN);
    frames(2);
    check(app.crashSend, "Report on GitHub works again after going back");
    tap(VK_RETURN);
    frames(2);
    check(!app.crashSend && !app.crashNoBrowser, "Open GitHub has the focus on that page");
    tap(VK_ESCAPE);
    frames(2);

    // The way from Play to that message, with the fake runner as the game.
    if (fs::exists(fakeRunner))
    {
        std::error_code ec;
        fs::remove_all(crashReportsDir(app.cfg), ec);
        const fs::path runner = app.cfg.runnerExe;
        app.cfg.runnerExe = fakeRunner;
        const auto play = [&](const wchar_t *kind) {
            SetEnvironmentVariableW(L"MOK_CRASH_TEST", kind);
            app.openCrashPopup = false;
            const bool ok = app.launchGame() && app.game.wait(40000);
            SetEnvironmentVariableW(L"MOK_CRASH_TEST", nullptr);
            return ok;
        };
        check(play(nullptr) && !app.gameEnded() && !app.openCrashPopup, "a game that ends normally: no message");
        check(play(L"access") && app.gameEnded() && app.openCrashPopup && app.crash.what.find("access violation") != std::string::npos &&
                  app.crashCount == 1,
              "a crash of the game: its own report is shown");
        check(play(L"fastfail") && app.gameEnded() && app.crash.what.find("0xC0000409") != std::string::npos && app.crashCount == 2,
              "an end without a report: the launcher writes and shows one");
        app.openCrashPopup = false;
        check(!app.lookForCrashReports(), "a report is shown once");
        app.cfg.runnerExe = runner;
        app.saveConfig();
    }

    log += failures == 0 ? "RESULT: all checks passed\n" : "RESULT: " + std::to_string(failures) + " check(s) FAILED\n";
    std::ofstream(dir / "uitest.log", std::ios::binary | std::ios::trunc) << log;
    return failures == 0 ? 0 : 1;
}

void attachParentConsole()
{
    if (AttachConsole(ATTACH_PARENT_PROCESS))
    {
        FILE *f = nullptr;
        freopen_s(&f, "CONOUT$", "w", stdout);
        freopen_s(&f, "CONOUT$", "w", stderr);
    }
}
} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (int code = 0; applyFromCommandLine(argc, argv, code)) // before anything else: this copy is the updater
        return code;
    fs::path root = findLauncherRoot(exeDirectory());
    fs::path snapshot;
    std::vector<std::string> keys; // --keys
    int snapshotFrames = 45;
    int snapshotW = 860, snapshotH = 900; // --size, for 96 dpi
    float snapshotScale = 0.0f;          // --scale, instead of the monitor's
    bool snapshotPrep = false;
    bool selftest = false;
    bool resetOnly = false;
    std::wstring addonList; // --set-addons
    fs::path addonFile, addonListFile, rendererListFile;
    int firstRenderer = mokrenderer::kProcessor; // --renderer
    bool askReset = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    bool showWizard = false;
    bool showCrash = false;
    bool showCrashText = false;
    int showUpdate = 0;
    bool showRenderers = false;
    int startTab = -1;
    fs::path uitestDir, uitestIso;
    fs::path selftestDir = exeDirectory() / "selftest";
    fs::path iconFrom, iconTo; // --make-icon
    fs::path fakeRunner = exeDirectory() / "mok_fake_runner.exe";
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring a = argv[i];
        const bool hasNext = i + 1 < argc && argv[i + 1][0] != L'-';
        if (a == L"--root" && hasNext)
            root = fs::absolute(argv[++i]);
        else if (a == L"--selftest")
        {
            selftest = true;
            if (hasNext)
                selftestDir = fs::absolute(argv[++i]);
        }
        else if (a == L"--fake-runner" && hasNext)
            fakeRunner = fs::absolute(argv[++i]);
        else if (a == L"--snapshot" && hasNext)
            snapshot = fs::absolute(argv[++i]);
        else if (a == L"--snapshot-prep") // snapshot: start preparing the shaders as a first launch does
            snapshotPrep = true;
        else if (a == L"--frames" && hasNext)
            snapshotFrames = _wtoi(argv[++i]);
        else if (a == L"--size" && i + 2 < argc) // snapshot: another window size
        {
            snapshotW = _wtoi(argv[++i]);
            snapshotH = _wtoi(argv[++i]);
        }
        else if (a == L"--keys" && hasNext) // snapshot: input before the picture
        {
            std::istringstream list(toUtf8(fs::path(argv[++i])));
            for (std::string k; list >> k;)
                keys.push_back(k);
        }
        else if (a == L"--scale" && hasNext) // snapshot: another display scale, 1.5 for 150 %
            snapshotScale = static_cast<float>(_wtof(argv[++i]));
        else if (a == L"--tab" && hasNext)
            startTab = _wtoi(argv[++i]);
        else if (a == L"--wizard") // snapshot: show the setup wizard
            showWizard = true;
        else if (a == L"--crash-report") // snapshot: show the message after a crash
            showCrash = true;
        else if (a == L"--crash-text") // snapshot: and the text for GitHub
            showCrash = showCrashText = true;
        else if (a == L"--update-page") // snapshot: a newer release was found; twice: and the question before the download
            ++showUpdate;
        else if (a == L"--ask-reset")
            askReset = true;
        else if (a == L"--reset-pc-settings")
            resetOnly = true;
        else if (a == L"--addons") // the installed-apps list opens this with "Modify"
            startTab = 4;
        else if (a == L"--set-addons" && hasNext) // all, none, preset or ids with commas; the installer uses it
            addonList = argv[++i];
        else if (a == L"--settings" && hasNext) // for --set-addons: the pc_settings.ini, if not the usual one
            addonFile = fs::absolute(argv[++i]);
        else if (a == L"--make-icon" && i + 2 < argc)
        {
            iconFrom = fs::absolute(argv[++i]);
            iconTo = fs::absolute(argv[++i]);
        }
        else if (a == L"--list-addons" && hasNext)
            addonListFile = fs::absolute(argv[++i]);
        else if (a == L"--list-renderers" && hasNext)
            rendererListFile = fs::absolute(argv[++i]);
        else if (a == L"--renderer" && hasNext) // for --set-addons with a new settings file: the renderer to begin with
            firstRenderer = mokrenderer::find(toUtf8(fs::path(argv[++i])));
        else if (a == L"--renderers") // snapshot: show "Change renderers"
            showRenderers = true;
        else if (a == L"--uitest" && hasNext)
            uitestDir = fs::absolute(argv[++i]);
        else if (a == L"--iso" && hasNext) // for --uitest: with the game's look
            uitestIso = fs::absolute(argv[++i]);
    }
    LocalFree(argv);
    if (!iconTo.empty())
        return makeGameIcon(iconFrom, iconTo) ? 0 : 1;
    if (!addonListFile.empty())
        return writeAddonList(addonListFile) ? 0 : 1;
    if (!rendererListFile.empty())
        return writeRendererList(rendererListFile) ? 0 : 1;

    {
        // The launcher's own crashes. Its reports go to the game's once launcher.ini has been read (below).
        const std::string dir = toUtf8((selftest ? selftestDir : root) / "crash_reports");
        const std::string settings = toUtf8(root / "pc_settings.ini");
        mokcrash::Options o;
        o.app = "The launcher";
        o.version = kLauncherVersion;
        o.directory = dir.c_str();
        o.settings = settings.c_str();
        o.testVariable = "MOK_LAUNCHER_CRASH_TEST"; // not the game's variable: the game inherits the environment
        mokcrash::install(o);
    }

    if (selftest)
    {
        attachParentConsole();
        std::string log;
        const int rc = runSelfTest(selftestDir, fakeRunner, log);
        std::ofstream(selftestDir / "selftest.log", std::ios::binary | std::ios::trunc) << log;
        std::fputs(log.c_str(), stdout);
        std::fflush(stdout);
        return rc;
    }

    if (resetOnly)
    {
        attachParentConsole();
        LauncherConfig cfg;
        cfg.load(root / "launcher.ini", root);
        std::string message;
        const bool ok = resetPcSettings(cfg.pcSettingsPath(), message, builtRenderers(cfg.runnerExe));
        std::fputs((message + "\n").c_str(), stdout);
        std::fflush(stdout);
        return ok ? 0 : 1;
    }
    if (!addonList.empty())
    {
        attachParentConsole();
        LauncherConfig cfg;
        cfg.load(root / "launcher.ini", root);
        mokaddon::State wanted;
        std::string message;
        const bool ok = addonsFromList(toUtf8(fs::path(addonList)), wanted, message) &&
                        setAddons(addonFile.empty() ? cfg.pcSettingsPath() : addonFile, wanted, message, builtRenderers(cfg.runnerExe), firstRenderer);
        std::fputs((message + "\n").c_str(), stdout);
        std::fflush(stdout);
        return ok ? 0 : 1;
    }
    const bool uitest = !uitestDir.empty();
    if (uitest)
    {
        std::error_code ec;
        fs::create_directories(uitestDir, ec);
        fs::remove(uitestDir / "launcher.ini", ec);
        fs::remove(uitestDir / "pc_settings.ini", ec);
        root = uitestDir;
    }
    const bool hidden = uitest || !snapshot.empty();

    // Only one launcher at a time (two would fight over the settings files).
    HANDLE single = CreateMutexW(nullptr, FALSE, L"MarkOfKriPcLauncher.SingleInstance");
    if (single && GetLastError() == ERROR_ALREADY_EXISTS && !hidden)
    {
        if (HWND other = FindWindowW(L"MarkOfKriLauncher", nullptr))
        {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }

    ImGui_ImplWin32_EnableDpiAwareness();
    const POINT origin = {0, 0};
    g_dpiScale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY));
    if (hidden && snapshotScale > 0.0f)
        g_dpiScale = snapshotScale;

    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, wndProc, 0, 0, inst, nullptr, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr,
                      L"MarkOfKriLauncher", nullptr};
    // 102: assets/MarkOfKri.ico, in the sizes Windows wants for the taskbar and the title bar.
    const auto icon = [&](int cx, int cy) {
        return static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(102), IMAGE_ICON, GetSystemMetrics(cx), GetSystemMetrics(cy), LR_DEFAULTCOLOR));
    };
    wc.hIcon = icon(SM_CXICON, SM_CYICON);
    wc.hIconSm = icon(SM_CXSMICON, SM_CYSMICON);
    RegisterClassExW(&wc);
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    g_anySize = !snapshot.empty();
    const int w = std::min(static_cast<int>(snapshotW * g_dpiScale), g_anySize ? 8192 : static_cast<int>(work.right - work.left));
    const int h = std::min(static_cast<int>(snapshotH * g_dpiScale), g_anySize ? 8192 : static_cast<int>(work.bottom - work.top));
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"Mark of Kri - Launcher", WS_OVERLAPPEDWINDOW,
                              work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2, w, h,
                              nullptr, nullptr, inst, nullptr);
    const BOOL dark = TRUE; // dark title bar to match
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    if (!createDevice(hwnd))
    {
        cleanupDevice();
        MessageBoxW(nullptr, L"Direct3D 11 could not be started.", L"Mark of Kri launcher", MB_ICONERROR);
        return 1;
    }
    if (!hidden)
    {
        ShowWindow(hwnd, SW_SHOWDEFAULT);
        UpdateWindow(hwnd);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr; // nothing to remember about the layout
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    applyStyle(g_dpiScale);
    loadFonts();
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);

    App app;
    app.root = root;
    app.hwnd = hwnd;
    app.testWindow = !snapshot.empty();
    app.audible = !hidden;
    app.load();
    if (uitest && !uitestIso.empty())
        app.cfg.isoPath = uitestIso;
    ui::sounds(app.cfg.menuSounds && app.audible);
    useGameLook(app.cfg.isoPath, app.cfg.elfFile(), hwnd, !hidden);
    mokcrash::setDirectory(toUtf8(crashReportsDir(app.cfg)).c_str(), toUtf8(app.cfg.pcSettingsPath()).c_str());
    if (!hidden)
        app.lookForCrashReports(); // the launcher was closed, or crashed itself
    if (showCrash)
    {
        app.crash = {{}, "", "crash", "The game stopped: access violation reading 0x18 (0xC0000005)",
                     "Cause: access violation reading 0x18 (0xC0000005)\nVersion: sample\nRenderer: Vulkan\nLevel: 13\nGraphics: sample card, driver 1.2\n"
                     "Windows: 11\nDisc: C:\\Games\\My disc.iso\nPlace: ps2EntryRunner.exe+0x1234\n", true};
        app.crashSend = showCrashText;
        app.openCrashPopup = true;
    }
    if (showUpdate)
    {
        app.update = evaluateReleases("[{\"tag_name\":\"v9.0.0\",\"name\":\"Mark of Kri 9.0.0\",\"body\":\"What is new.\",\"assets\":[{\"name\":\"MarkOfKri_Setup_9.0.0.exe\",\"size\":75853926,\"digest\":\"sha256:" +
                                          std::string(64, 'a') + "\",\"browser_download_url\":\"https://github.com/glhj2814/MarkOfKriRecomp/releases/download/v9.0.0/MarkOfKri_Setup_9.0.0.exe\"}]}]", "0.1.0");
        app.updateKnown = true;
        app.askUpdate = showUpdate > 1;
        startTab = 8;
    }
    app.openResetPopup = askReset && !uitest;
    app.selectTab = startTab;
    if (showRenderers)
        app.askForRenderers();
    // First run: no disc image or no game program yet. Hidden test windows only on request.
    app.wizard.openRequest = showWizard || (!hidden && !app.gameFilesReady());
    if (!hidden)
        app.readUpdateResult();
    if (!hidden && app.cfg.checkUpdates) // the user opted in
        app.checkForUpdates();
    static App *keyTarget;
    keyTarget = &app;
    g_keyFilter = [](HWND, UINT msg, WPARAM wp, LPARAM lp) { return keyTarget->filterKey(msg, wp, lp); };
    if (uitest)
    {
        const int rc = runUiTest(app, uitestDir, fakeRunner);
        g_keyFilter = nullptr;
        ui::stop();
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        cleanupDevice();
        DestroyWindow(hwnd);
        return rc;
    }

    bool done = false;
    while (!done)
    {
        // Idle: wait for input instead of spinning (the game shares this GPU). 50 ms keeps the
        // controller responsive; animations (preparing, popups) run at full rate.
        const bool animating = app.prep == Prep::Running || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) ||
                               app.capture.active || app.capture.suppress || !app.vulkanKnown || !snapshot.empty() ||
                               app.wizard.job.active() || app.wizard.openRequest || app.updateJob.active() || app.download.active() || app.rendererJobActive ||
                               app.framesDrawn < 3 || ui::settling();
        if (!animating)
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done)
            break;

        app.pollRenderers();
        // First launch or update: prepare the shaders right away (not in snapshot mode).
        // After the setup wizard, if that was needed first.
        // And after any open question (Shift at start: opening the preparation pop-up would close it).
        // And after the check of this PC, which decides the renderer to prepare them for.
        if (!app.autoPrepDone && app.framesDrawn >= 1 && app.vulkanKnown && !app.openRendererPopup && !app.rendererJobActive && !app.wizard.open && !app.wizard.openRequest &&
            !app.openResetPopup && !app.openCrashPopup && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) &&
            (snapshot.empty() || snapshotPrep) && (app.gameFilesReady() || snapshotPrep))
        {
            app.autoPrepDone = true;
            if (app.prep == Prep::Needed)
                app.startPrep();
        }
        app.pollPrep();
        app.pollJobs();

        if (app.requestPlay)
        {
            app.requestPlay = false;
            app.refreshPrepState();
            if (!app.isoExists())
                app.setStatus("Choose your Mark of Kri disc image first.", true);
            else if (!app.elfExists())
                app.setStatus("Set up the game files first.", true);
            else if (app.rendererJobActive)
                app.setStatus("The renderers are being changed. Try again in a moment.", true);
            else if (app.prep == Prep::Needed)
            {
                app.playAfterPrep = true;
                app.startPrep();
            }
            else if (app.launchGame())
            {
                app.playAfterPrep = false;
                app.gameRunningHidden = true;
            }
        }
        if (app.gameRunningHidden)
        {
            app.gameRunningHidden = false;
            ShowWindow(hwnd, SW_HIDE);
            if (!app.cfg.keepOpen && single)
            {
                CloseHandle(single); // as if it had closed: another launcher can start
                single = nullptr;
            }
            while (app.game.running())
            {
                MSG m;
                while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
                    DispatchMessageW(&m);
                Sleep(200);
            }
            const bool crashed = app.gameEnded();
            if (!app.cfg.keepOpen && !crashed)
                break;
            app.setStatus("The game closed (exit code " + std::to_string(app.game.exitCode()) + ").", app.game.exitCode() != 0);
            loadGameSettings(app.cfg.pcSettingsPath(), app.settings, app.settingsIni); // changed in the game's menus
            app.readRenderers(); // did its renderer start?
            if (!app.rendererNotice.empty())
                app.setStatus(app.rendererNotice, true);
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
        }
        if (app.quit)
            break;

        if (g_occluded && g_swapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED)
        {
            Sleep(10);
            continue;
        }
        g_occluded = false;
        followWindow();

        app.updateInput();
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        if (!keys.empty())
            pressKeys(keys, app.framesDrawn);
        ImGui::NewFrame();
        ui::frame(!snapshot.empty());
        drawUi(app);
        drawFrame();
        ++app.framesDrawn;
        if (!snapshot.empty() && app.framesDrawn >= snapshotFrames)
        {
            saveBackBuffer(snapshot);
            break;
        }
        const HRESULT hr = g_swapChain->Present(1, 0);
        g_occluded = hr == DXGI_STATUS_OCCLUDED;
    }

    g_keyFilter = nullptr;
    ui::stop();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    cleanupDevice();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, inst);
    if (single)
        CloseHandle(single);
    return 0;
}
