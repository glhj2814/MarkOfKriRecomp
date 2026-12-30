// The setup's window in the launcher's look. See setup_look.h.
//
// The window's thread only draws and takes what is ready: copying, building and removing are programs of their own, and the
// disc image, the folder and the PC are looked at on other threads. So it answers at every moment, however slow those are.
#include "setup_look.h"

#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>

#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

using namespace mokl;

namespace moksetup
{
namespace
{
ImFont *g_reading = nullptr; // for the licence, which is long and set in columns
ITaskbarList3 *g_taskbar = nullptr;
constexpr float kCopyShare = 0.10f;
std::function<bool()> g_picture; // draws one

template <class T> bool ready(std::future<T> &f) { return f.valid() && f.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }
// MOK_TEST_SLOW: every look at a file, a folder or the PC takes so many seconds longer
void testDelay()
{
    wchar_t t[16] = {};
    if (GetEnvironmentVariableW(L"MOK_TEST_SLOW", t, 16))
        Sleep(static_cast<DWORD>(_wtoi(t)) * 1000);
}
double seconds(Clock::time_point since) { return std::chrono::duration<double>(Clock::now() - since).count(); }
std::string utf8(const std::wstring &s) { return toUtf8(fs::path(s)); }
std::string timeText(double s)
{
    char t[48];
    const int all = static_cast<int>(s);
    if (all < 60)
        std::snprintf(t, sizeof(t), "%d s", all);
    else
        std::snprintf(t, sizeof(t), "%d min %02d s", all / 60, all % 60);
    return t;
}

fs::path pickFile(HWND owner)
{
    wchar_t file[32768] = L"";
    OPENFILENAMEW o = {};
    o.lStructSize = sizeof(o);
    o.hwndOwner = owner;
    o.lpstrFilter = L"Disc image or game program (*.iso; SCUS_971.40)\0*.iso;SCUS_971.40\0All files\0*.*\0";
    o.lpstrFile = file;
    o.nMaxFile = static_cast<DWORD>(std::size(file));
    o.lpstrTitle = L"Choose your copy of The Mark of Kri (USA)";
    o.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR | OFN_EXPLORER;
    return GetOpenFileNameW(&o) ? fs::path(file) : fs::path();
}
fs::path pickFolder(HWND owner)
{
    fs::path picked;
    IFileOpenDialog *d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d))))
        return picked;
    DWORD options = 0;
    d->GetOptions(&options);
    d->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
    d->SetTitle(L"Choose the folder for the port");
    IShellItem *item = nullptr;
    PWSTR name = nullptr;
    if (SUCCEEDED(d->Show(owner)) && SUCCEEDED(d->GetResult(&item)))
    {
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name)))
        {
            picked = name;
            CoTaskMemFree(name);
            std::error_code ec;
            // Of a folder with other things in it, a new one inside.
            if (!fs::is_empty(picked, ec) && !installedIn(picked))
                picked /= "MarkOfKri";
        }
        item->Release();
    }
    d->Release();
    return picked;
}

void taskbar(HWND hwnd, TBPFLAG state, float done)
{
    if (!g_taskbar)
        return;
    g_taskbar->SetProgressState(hwnd, state);
    if (state == TBPF_NORMAL || state == TBPF_ERROR)
        g_taskbar->SetProgressValue(hwnd, static_cast<ULONGLONG>(done * 1000.0f), 1000);
}

std::wstring iniValue(const fs::path &file, const wchar_t *key)
{
    wchar_t out[4096];
    GetPrivateProfileStringW(L"desktop_shortcut", key, L"", out, static_cast<DWORD>(std::size(out)), file.c_str());
    return out;
}
} // namespace

// ---- what happens -------------------------------------------------------------------------------
void Setup::go(Page to)
{
    page = to;
    framesOnPage = 0;
}

void Setup::ask(std::string title, std::string text, std::string yes, std::string no, std::function<void()> onYes)
{
    question = {std::move(title), std::move(text), std::move(yes), std::move(no), std::move(onYes), true};
}

void Setup::chooseDisc(const std::string &file)
{
    if (file.empty())
        return;
    disc = file;
    copy.reset();
    later = false;
    waitingSince = Clock::now();
    if (!reading.valid()) // else poll() starts again when that one is done
        reading = std::async(std::launch::async, [p = fromUtf8(file)] { testDelay(); return readCopy(p); });
    discRead = file;
}

void Setup::loadChoices()
{
    if (!pc || choicesOf == folder)
        return;
    choices = choicesFor(root(), *pc);
    choicesOf = folder;
}

void Setup::next()
{
    switch (page)
    {
    case Page::Disc:
        if (!copy || !copy->usable)
            return;
        mode == Mode::Install && !installed ? go(Page::Licence) : startBuild();
        break;
    case Page::Licence: go(Page::Folder); break;
    case Page::Folder:
        waitingSince = Clock::now();
        if (!checkingFolder.valid()) // poll() goes on
            checkingFolder = std::async(std::launch::async, [f = folder] { testDelay(); return checkFolder(f); });
        break;
    case Page::Renderers: go(Page::AddOns); break;
    case Page::AddOns: startCopy(); break;
    case Page::Done:
        if (built)
        {
            if (!test)
                open(root() / "app/MarkOfKriLauncher.exe");
            quit = true;
        }
        else
            go(Page::Disc);
        break;
    case Page::Failed: failedTask == Task::Copy ? startCopy() : failedTask == Task::Remove ? startRemoval() : startBuild(); break;
    case Page::Remove:
        if (deleteSaves)
            ask("Delete all saved games?", "All saved games of the port are deleted. This cannot be undone.", "Delete", "Keep them", [this] { startRemoval(); });
        else
            startRemoval();
        break;
    case Page::Removed: quit = true; break;
    case Page::Work: break;
    }
}

void Setup::back()
{
    switch (page)
    {
    case Page::Licence: go(Page::Disc); break;
    case Page::Folder: go(Page::Licence); break;
    case Page::Renderers: go(Page::Folder); break;
    case Page::AddOns: go(Page::Renderers); break;
    case Page::Failed:
        if (failedTask == Task::Copy)
            go(Page::Folder);
        else if (failedTask == Task::Build)
            go(Page::Disc);
        else
            wantClose();
        break;
    case Page::Work: askStop(); break;
    default: wantClose();
    }
}

void Setup::askStop()
{
    if (task == Task::Build)
        ask("Stop building?", "Finished pieces are kept, and the next start goes on from there.", "Stop", "Go on", [this] {
            if (task != Task::Build)
                return;
            stopped = true;
            if (program)
                program->kill(); // else poll() does it as soon as it has started
        });
}

void Setup::wantClose()
{
    if (page == Page::Work && task != Task::Build)
    {
        note = task == Task::Remove ? "This takes only a moment and cannot be stopped." : "The files are being copied. This takes a minute at most and cannot be stopped.";
        return;
    }
    if (page == Page::Work)
        ask("Stop building and close?", "Finished pieces are kept. \"Build or repair the game\" in the Start menu goes on from there.", "Close", "Go on", [this] { quit = true; });
    else if (mode == Mode::Install && !installed && page != Page::Failed)
        ask("Leave the setup?", "Nothing has been installed yet.", "Leave", "Stay", [this] { quit = true; });
    else
        quit = true;
}

void Setup::begin(Task what, const char *text)
{
    task = what;
    stopped = false;
    step = text;
    detail = hint = note = "";
    begun = heard = Clock::now();
    compilingFrom = -1.0f;
    go(Page::Work);
}

void Setup::fail(std::string what, std::string todo)
{
    failedTask = task;
    task = Task::None;
    step = std::move(what);
    hint = std::move(todo);
    go(Page::Failed);
}

// Windows and virus scanners read a large program before it starts, so this can take seconds as well.
void Setup::launch(std::wstring command, fs::path where, bool together, std::string what, std::string todo)
{
    notStarted = {std::move(what), std::move(todo)};
    program.reset();
    starting = std::async(std::launch::async, [command = std::move(command), where = std::move(where), together] {
        auto p = std::make_unique<Program>();
        return p->start(command, where, together) ? std::move(p) : nullptr;
    });
}

void Setup::startCopy()
{
    std::wstring command = quoted(installer.wstring()) + L" /S /RENDERERS=" + fs::path(mokrenderer::listOf(choices.renderers)).wstring() + L" /ADDONS=" +
                           fs::path(addonList(choices.addons)).wstring() + (shortcut ? L" /DESKTOPSHORTCUT" : L"") + L" /D=" + fs::path(root()).make_preferred().wstring();
    messages.clear();
    done = 0.0f;
    begin(Task::Copy, "Copying the program files");
    messages.push_back("Folder: " + folder);
    // Not tied to this window: half a copy would be worse than one that finishes.
    launch(command, fs::temp_directory_path(), false, "The files could not be copied", "The setup file was moved, or a virus scanner blocks it. Start it again.");
}

void Setup::startBuild()
{
    wchar_t other[32768] = {};
    if (test)
        GetEnvironmentVariableW(L"MOK_TEST_ENGINE", other, static_cast<DWORD>(std::size(other)));
    const fs::path engine = other[0] ? fs::path(other) : root() / "kit/mokbuild.py", python = root() / "kit/python/python.exe";
    const std::wstring command = quoted(fs::path(python).make_preferred().wstring()) + L" -I -B " + quoted(fs::path(engine).make_preferred().wstring()) + L" build --json --root " +
                                 quoted(root().wstring()) + L" --source " + quoted(fromUtf8(disc).wstring()) + (shortcut ? L" --shortcut yes" : L" --shortcut no");
    built = false;
    logFile.clear();
    done = mode == Mode::Install ? kCopyShare : 0.0f;
    begin(Task::Build, "Starting");
    launch(command, root(), true, "The build could not be started", "A program file is missing or blocked, perhaps by a virus scanner. Run the installer again; saves and settings are kept.");
}

void Setup::startRemoval()
{
    const std::wstring command = quoted(installer.wstring()) + L" /S" + (deleteSaves ? L" /DELETESAVES" : L"") + (deleteSettings ? L" /DELETESETTINGS" : L"") +
                                 (deleteReports ? L" /DELETEREPORTS" : L"") + L" _?=" + fs::path(root()).make_preferred().wstring();
    done = -1.0f;
    begin(Task::Remove, "Removing the port");
    launch(command, fs::temp_directory_path(), false, "The uninstaller could not be started", "A virus scanner may be blocking it. Try again.");
}

// One line of mokbuild.py. The steps' shares of the whole are those of a real build.
void Setup::onEvent(const std::string &line)
{
    static constexpr float kEnds[] = {0.0f, 0.02f, 0.07f, 0.18f, 0.96f, 0.98f, 1.0f};
    const auto text = [&](const char *key) { return utf8(eventValue(line, key)); };
    const auto place = [&](float inBuild) {
        const float from = mode == Mode::Install ? kCopyShare : 0.0f;
        done = std::max(done, from + (1.0f - from) * inBuild);
    };
    const std::string event = text("event");
    if (event == "step")
    {
        const int n = std::clamp(std::atoi(text("n").c_str()), 1, 6);
        stepNow = n;
        step = text("text");
        detail.clear();
        place(kEnds[n - 1]);
        messages.push_back("Step " + text("n") + " of " + text("of") + ": " + step);
    }
    else if (event == "progress")
    {
        const float part = std::clamp(static_cast<float>(std::atof(text("percent").c_str())) / 100.0f, 0.0f, 1.0f);
        char percent[16];
        std::snprintf(percent, sizeof(percent), ": %.0f%%", part * 100.0f);
        detail = text("text") + percent;
        place(kEnds[stepNow - 1] + (kEnds[stepNow] - kEnds[stepNow - 1]) * part);
        if (stepNow == 4)
        {
            if (compilingFrom < 0.0f)
                compilingFrom = part, compiling = Clock::now();
            const double passed = seconds(compiling);
            if (part - compilingFrom >= 0.03f && passed >= 20.0)
            {
                const int minutes = static_cast<int>(passed * (1.0f - part) / (part - compilingFrom) / 60.0) + 1;
                detail += ", about " + std::to_string(minutes) + (minutes == 1 ? " minute left" : " minutes left");
            }
        }
    }
    else if (event == "warning")
        note = text("text"), messages.push_back("Note: " + note);
    else if (event == "info")
        messages.push_back(text("text"));
    else if (event == "log")
        logFile = fs::path(eventValue(line, "path"));
    else if (event == "output")
        messages.push_back(text("text"));
    else if (event == "done")
        built = true, playable = text("playable") == "true";
    else if (event == "error")
        hint = text("hint"), errorText = text("text");
    if (messages.size() > 400)
        messages.erase(messages.begin(), messages.begin() + 100);
}

void Setup::onEnd(unsigned long code)
{
    const std::string number = " (code " + std::to_string(static_cast<long>(code)) + ")";
    switch (task)
    {
    case Task::Copy:
        if (code == 0 || code == 9 || code == 10)
        {
            installed = true;
            messages.push_back("The files are in place");
            std::string kept = code == 9 ? "The add-ons could not be saved; choose them in the launcher." : "";
            if (later)
            {
                done = 1.0f;
                task = Task::None;
                note = kept;
                go(Page::Done);
                return;
            }
            startBuild();
            note = kept;
            return;
        }
        fail(code == 3   ? "The folder contains other files"
             : code == 4 ? "There is not enough disk space"
             : code == 7 ? "The game, its launcher or a build is still running"
             : code == 8 ? "Not every file could be written"
                         : "The files could not be copied" + number,
             code == 3   ? "Go back and choose an empty or a new folder."
             : code == 4 ? "Free some space and try again, or go back and choose a folder on another drive."
             : code == 7 ? "Close it and try again."
             : code == 8 ? "Close programs that use the folder, check the free space, and try again."
                         : "Try again. If a virus scanner reports something, allow the setup there. Nothing of your saves and settings was changed.");
        return;
    case Task::Remove:
        if (code == 0)
        {
            removed = true;
            task = Task::None;
            go(Page::Removed);
        }
        else
            fail(code == 7 ? "The game, its launcher or a build is still running" : "The port could not be removed" + number, code == 7 ? "Close it and try again." : "Restart the PC and try again.");
        return;
    case Task::Build:
        if (stopped)
        {
            fail("Stopped", "Choose Try again to go on. Finished pieces are kept.");
            built = false;
        }
        else if (built && code == 0)
        {
            done = 1.0f;
            task = Task::None;
            step = detail = "";
            keepMenuSounds(root(), sounds);
            go(Page::Done);
        }
        else if (!errorText.empty())
            fail(errorText, hint);
        else // without a word: killed, or crashed
        {
            built = false;
            fail("The build ended unexpectedly" + number, "Finished pieces are kept: Try again goes on where it was. If it happens again, report it with the log file.");
        }
        errorText.clear();
        return;
    case Task::None: return;
    }
}

void Setup::poll()
{
    if (ready(reading))
    {
        Copy c = reading.get();
        if (discRead != disc) // another one was chosen meanwhile
        {
            discRead = disc;
            reading = std::async(std::launch::async, [p = fromUtf8(disc)] { testDelay(); return readCopy(p); });
        }
        else
        {
            if (c.look.native)
                showGameLook(c.look);
            c.look = {};
            copy = std::move(c);
        }
    }
    if (ready(checkingPc))
        pc = checkingPc.get();
    if (page == Page::Renderers || page == Page::AddOns)
        loadChoices();
    if (ready(checkingFolder))
    {
        folderCheck = checkingFolder.get();
        if (page == Page::Folder && folderCheck.problem.empty())
        {
            const auto on = [this] {
                spaceAccepted = true;
                waitingSince = Clock::now();
                go(Page::Renderers);
            };
            if (folderCheck.freeMb < needMb && !spaceAccepted)
                ask("Not much space", "Installing and building need about " + std::to_string(needMb) + " MB; " + std::to_string(folderCheck.freeMb) + " MB are free on " + folderCheck.drive + ". Continue anyway?",
                    "Continue", "Go back", on);
            else
                go(Page::Renderers);
            waitingSince = Clock::now(); // for the PC
        }
    }
    if (ready(starting) && !(program = starting.get()))
        fail(notStarted.first, notStarted.second);
    if (program && stopped)
        program->kill();
    if (program && program->active())
    {
        for (const std::string &line : program->lines())
        {
            heard = Clock::now();
            if (task == Task::Build && !stopped)
                onEvent(line);
        }
        if (task == Task::Copy && needMb > 0) // the setup says nothing while it unpacks, but Windows counts what it writes
        {
            const float part = std::min(1.0f, static_cast<float>(static_cast<double>(program->written() >> 20) / std::max<double>(1.0, static_cast<double>(copyMb))));
            if (part * kCopyShare > done)
                done = part * kCopyShare, heard = Clock::now();
        }
        unsigned long code = 0;
        if (program->ended(code))
        {
            program.reset();
            onEnd(code);
        }
    }
    taskbar(hwnd, page == Page::Work ? (done < 0.0f ? TBPF_INDETERMINATE : TBPF_NORMAL) : page == Page::Failed && !stopped ? TBPF_ERROR : TBPF_NOPROGRESS, std::max(done, 0.0f));
}

// ---- pages --------------------------------------------------------------------------------------
namespace
{
Setup *g_setup = nullptr;

// Every control is noted, so that a test can go to it and see that it can be reached.
void noted(const char *label)
{
    if (!g_setup->test)
        return;
    const char *end = ImGui::FindRenderedTextEnd(label);
    const std::string name = end == label ? label : std::string(label, end);
    if (ImGui::GetCurrentContext()->LastItemData.ItemFlags & ImGuiItemFlags_Disabled)
        return; // as good as not there
    g_setup->places[name] = {ImGui::GetItemRectMin(), ImGui::GetItemRectMax()};
    if (ImGui::IsItemFocused())
        g_setup->focused = name;
}
bool button(const char *label, const ImVec2 &size = ImVec2(0, 0), bool main = false)
{
    const bool pressed = ui::button(label, size, main);
    noted(label);
    return pressed;
}
bool box(const char *label, bool *v)
{
    const bool pressed = ui::checkbox(label, v);
    noted(label);
    return pressed;
}
void text(const ImVec4 &colour, const std::string &s)
{
    ImGui::PushStyleColor(ImGuiCol_Text, colour);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(s.c_str(), s.c_str() + s.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}
void explain(const std::string &s) // below a tick box
{
    ImGui::Indent(ImGui::GetFrameHeightWithSpacing());
    text(kDim, s);
    ImGui::Unindent(ImGui::GetFrameHeightWithSpacing());
}
int growText(ImGuiInputTextCallbackData *d)
{
    if (d->EventFlag == ImGuiInputTextFlags_CallbackResize)
    {
        std::string &s = *static_cast<std::string *>(d->UserData);
        s.resize(static_cast<size_t>(d->BufTextLen));
        d->Buf = s.data();
    }
    return 0;
}
// A line of text with "Browse..." behind it.
bool pathRow(const char *id, const char *hint, std::string &value)
{
    const float em = ImGui::GetFontSize(), wide = em * 6.5f;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - wide - ImGui::GetStyle().ItemSpacing.x);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, kDim);
    const bool changed = ImGui::InputTextWithHint(id, hint, value.data(), value.capacity() + 1, ImGuiInputTextFlags_CallbackResize, growText, &value);
    ImGui::PopStyleColor();
    noted(id);
    ImGui::SameLine();
    return changed;
}

// For what another thread looks at. NEXT is grey until then, so it must be plain that something is going on.
void waiting(const std::string &what, Clock::time_point since)
{
    const double t = seconds(since);
    text(kDim, what + (t < 3.0 ? "..." : "... " + timeText(t) + (t < 15.0 ? "" : ". It is still working; a slow or sleeping drive takes its time.")));
    ui::progress(-1.0f * static_cast<float>(ImGui::GetTime()), ImVec2(-FLT_MIN, ImGui::GetFontSize() * 1.2f), "");
}

void discPage(Setup &s)
{
    const bool first = s.mode == Mode::Install && !s.installed;
    if (first)
        text(kPale, "This installs the PC port and then builds the game on this PC from your own copy of The Mark of Kri (USA, SCUS-97140). "
                    "The installer contains no part of the game.");
    text(first ? kDim : kPale, first ? "If the port is installed already, it is updated or repaired; saves and settings are kept."
                                     : "The game is built on this PC from your own copy of The Mark of Kri (USA, SCUS-97140).");
    ImGui::Spacing();
    text(kPale, "Choose the .iso image of your disc:");
    std::string before = s.disc;
    pathRow("##disc", "No disc image chosen yet", s.disc);
    if (ImGui::IsItemDeactivatedAfterEdit())
        s.chooseDisc(s.disc);
    else if (before != s.disc)
        s.copy.reset();
    if (s.framesOnPage == 0 && !(s.copy && s.copy->usable))
        ImGui::SetKeyboardFocusHere();
    if (button("Browse...", ImVec2(ImGui::GetFontSize() * 6.5f, 0)) && !s.test)
        s.dialog = [&s] {
            if (const fs::path p = pickFile(s.hwnd); !p.empty())
                s.chooseDisc(toUtf8(p));
        };
    if (s.reading.valid())
        waiting("Looking at the file", s.waitingSince);
    else if (s.copy)
        text(!s.copy->usable ? kBad : s.copy->playable ? kGood : kAccent, s.copy->usable && s.copy->playable ? "This is the right game." : s.copy->message);
    else
        text(kDim, "You can also drop the file on this window.");
    ImGui::Spacing();
    text(kDim, "Your copy is only read, never changed or sent anywhere. SCUS_971.40 from the disc is enough to build, but not to play.");
    if (first)
    {
        ImGui::Spacing();
        if (button("Install now, choose my copy later"))
        {
            s.later = true;
            s.go(Page::Licence);
        }
    }
    else
    {
        ImGui::BeginDisabled(s.shortcutThere);
        box("Make a desktop shortcut once the game is built", &s.shortcut);
        ImGui::EndDisabled();
        if (s.builtBefore)
        {
            ImGui::Spacing();
            text(kDim, "The game is built already. Building again checks it and repairs what is missing.");
            if (button("Open the launcher"))
            {
                if (!s.test)
                    open(s.root() / "app/MarkOfKriLauncher.exe");
                s.quit = true;
            }
        }
    }
}

void licencePage(Setup &s)
{
    text(kPale, "The port is free software: you may use, change and share it under these terms.");
    text(kDim, "Page Up and Page Down, the mouse wheel or the right stick move the text.");
    const float line = ImGui::GetFontSize();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(line * 0.7f, line * 0.5f));
    ImGui::BeginChild("licence", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoNav);
    ImGui::PopStyleVar();
    ImGui::PushFont(g_reading, ImGui::GetStyle().FontSizeBase * 0.85f);
    // Set in 80 columns: smaller letters rather than broken lines in a narrow window.
    const float wide = ImGui::CalcTextSize("0").x * 80.0f, room = ImGui::GetContentRegionAvail().x;
    if (wide > room)
    {
        ImGui::PopFont();
        ImGui::PushFont(g_reading, ImGui::GetStyle().FontSizeBase * 0.85f * std::max(0.7f, room / wide));
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(s.licence.c_str(), s.licence.c_str() + s.licence.size());
    ImGui::PopTextWrapPos();
    ImGui::PopFont();
    const float page = ImGui::GetWindowHeight() * 0.85f, stick = ImGui::GetIO().DeltaTime * line * 40.0f;
    const auto held = [&](ImGuiKey k) { return s.active ? ImGui::GetKeyData(k)->AnalogValue : 0.0f; };
    ImGui::SetScrollY(ImGui::GetScrollY() + page * (ImGui::IsKeyPressed(ImGuiKey_PageDown) ? 1.0f : ImGui::IsKeyPressed(ImGuiKey_PageUp) ? -1.0f : 0.0f) +
                      stick * (held(ImGuiKey_GamepadRStickDown) - held(ImGuiKey_GamepadRStickUp)));
    ImGui::EndChild();
}

void folderPage(Setup &s)
{
    text(kPale, "The port, the game built from your copy, your saves and your settings go in this folder:");
    std::string before = s.folder;
    pathRow("##folder", "Choose a folder", s.folder);
    if (before != s.folder)
        s.folderCheck = {}, s.spaceAccepted = false;
    if (button("Browse...", ImVec2(ImGui::GetFontSize() * 6.5f, 0)) && !s.test)
        s.dialog = [&s] {
            if (const fs::path p = pickFolder(s.hwnd); !p.empty())
                s.folder = toUtf8(p), s.folderCheck = {}, s.spaceAccepted = false;
        };
    if (!s.folderCheck.problem.empty())
        text(kBad, s.folderCheck.problem);
    else if (s.checkingFolder.valid())
        waiting("Looking at the folder", s.waitingSince);
    else if (s.folderCheck.installed)
        text(kGood, "The port is here already. It is updated or repaired; saves and settings are kept.");
    text(kDim, "About " + std::to_string(s.needMb) + " MB are needed while installing and building.");
    ImGui::Spacing();
    box("Make a desktop shortcut once the game is built", &s.shortcut);
}

void renderersPage(Setup &s)
{
    text(kPale, "What draws the game. It contains only what you tick here. You can change this later in the launcher, without internet.");
    if (!s.pc)
    {
        ImGui::Spacing();
        waiting("Checking what this PC can run", s.waitingSince);
        return;
    }
    text(kDim, s.pc->known ? s.pc->reason + " " + s.pc->notes : "This PC could not be checked, so nothing is ruled out here. Direct3D 11 runs on most PCs.");
    ImGui::Spacing();
    for (int i = 0; i < mokrenderer::kCount; ++i)
    {
        const mokrenderer::Info &r = mokrenderer::kRenderers[i];
        bool on = (s.choices.renderers & mokrenderer::bit(i)) != 0;
        // One that was chosen before can always be taken out.
        ImGui::BeginDisabled(!r.here || (!s.pc->usable(i) && !on));
        const std::string label = r.label + std::string(s.pc->known && s.pc->recommended == r.id ? " (recommended)" : "");
        if (box(label.c_str(), &on))
            s.choices.renderers ^= mokrenderer::bit(i);
        ImGui::EndDisabled();
        const std::string why = !r.here ? "Not available in this version." : s.pc->known ? s.pc->renderers[static_cast<size_t>(i)].reason : "";
        if (!why.empty())
            explain(why);
    }
    text(s.choices.renderers ? kDim : kAccent, "With nothing ticked the processor draws the game, at the PS2's own resolution.");
}

void addOnsPage(Setup &s)
{
    text(kPale, "Tick what you want. With nothing ticked the game is like the original. You can change this later in the launcher.");
    const bool noVulkan = !(s.choices.renderers & mokrenderer::bit(mokrenderer::kVulkan));
    mokaddon::State &chosen = s.choices.addons;
    for (const auto &[label, on] : {std::pair("Tick all", true), std::pair("Untick all", false)})
    {
        if (button(label))
            for (const mokaddon::Addon &a : mokaddon::kAddons)
                if (!(noVulkan && a.vulkan))
                    chosen.set(a.id, on);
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
        bool on = chosen.ticked[static_cast<size_t>(mokaddon::indexOf(a.id))];
        const bool off = noVulkan && a.vulkan; // keeps its tick, for when the renderer is added
        ImGui::BeginDisabled(off);
        if (box(a.label, &on))
            chosen.set(a.id, on);
        ImGui::EndDisabled();
        explain(off ? "Needs the Vulkan renderer, which is not ticked." : a.text);
    }
}

void messageList(Setup &s, float height)
{
    if (s.messages.empty() || height < ImGui::GetFontSize() * 3.0f)
        return;
    ImGui::BeginChild("messages", ImVec2(0, height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoNav);
    for (const std::string &m : s.messages)
        text(kDim, m);
    if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - ImGui::GetFontSize() * 3.0f)
        ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
}

void workPage(Setup &s)
{
    const float em = ImGui::GetFontSize();
    text(kPale, s.step);
    ImGui::Spacing();
    const float wave = static_cast<float>(ImGui::GetTime());
    ui::progress(s.done < 0.0f ? -wave : s.done, ImVec2(-FLT_MIN, em * 1.5f), s.done < 0.0f ? "" : nullptr);
    {
        // A light runs along the bar as long as this window is alive, also while a step has nothing to report.
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        const float at = a.x + (b.x - a.x + em * 6.0f) * std::fmod(wave * 0.35f, 1.0f) - em * 6.0f, middle = at + em * 3.0f;
        ImDrawList *d = ImGui::GetWindowDrawList();
        d->PushClipRect(a, b, true);
        const ImU32 none = IM_COL32(255, 255, 255, 0), light = IM_COL32(255, 255, 255, 46);
        d->AddRectFilledMultiColor(ImVec2(at, a.y), ImVec2(middle, b.y), none, light, light, none);
        d->AddRectFilledMultiColor(ImVec2(middle, a.y), ImVec2(middle + em * 3.0f, b.y), light, none, none, light);
        d->PopClipRect();
    }
    text(kDim, (s.detail.empty() ? "" : s.detail + ".  ") + "Time so far: " + timeText(seconds(s.begun)));
    if (const double quiet = seconds(s.heard); quiet > 15.0)
        text(kDim, "Still working. This part has reported nothing for " + timeText(quiet) + ", which is normal on a busy or slow PC.");
    if (!s.note.empty())
        text(kAccent, s.note);
    if (s.task == Task::Build)
        text(kDim, "Building happens once and can take a while. You can keep using the PC.");
    ImGui::Spacing();
    messageList(s, ImGui::GetContentRegionAvail().y);
}

void logButton(Setup &s)
{
    if (s.logFile.empty())
        return;
    text(kDim, "Log file: " + toUtf8(s.logFile));
    if (button("Open log") && !s.test)
        open(s.logFile, L"notepad.exe");
}

void donePage(Setup &s)
{
    text(s.built ? kGood : kPale, s.built ? "The game is ready." : "The port is installed. One step is left: building the game from your own copy.");
    ImGui::Spacing();
    text(kPale, !s.built    ? "Do it now, or later with \"Build or repair the game\" in the Start menu."
                : s.playable ? "Play opens the launcher."
                             : "Play opens the launcher. There, choose your .iso disc image: the game reads levels, sound and movies from it.");
    if (!s.note.empty())
        text(kAccent, s.note);
    ImGui::Spacing();
    logButton(s);
}

void failedPage(Setup &s)
{
    text(s.stopped ? kPale : kBad, s.step + ".");
    ImGui::Spacing();
    if (!s.hint.empty())
        text(kPale, s.hint);
    if (!s.note.empty())
        text(kAccent, s.note);
    logButton(s);
    ImGui::Spacing();
    messageList(s, ImGui::GetContentRegionAvail().y);
}

void removePage(Setup &s)
{
    text(kPale, "The port, the game built from your copy and the extracted game program are removed. Your disc image is not touched.");
    text(kPale, "Saves and settings stay in " + s.folder + ", and a later install in the same folder uses them again.");
    ImGui::Spacing();
    box("Also delete my saved games (cannot be undone)", &s.deleteSaves);
    box("Also delete my settings and mods", &s.deleteSettings);
    box("Also delete the crash reports", &s.deleteReports);
}

void removedPage(Setup &s)
{
    text(kGood, "The port was removed.");
    if (!s.deleteSaves || !s.deleteSettings)
        text(kPale, std::string(!s.deleteSaves && !s.deleteSettings ? "Saves and settings" : !s.deleteSaves ? "Saves" : "Settings") + ", if there were any, are still in " + s.folder + ".");
}

void drawQuestion(Setup &s)
{
    Question &q = s.question;
    if (q.ask && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
    {
        ImGui::OpenPopup(q.title.c_str());
        q.ask = false;
    }
    const float em = ImGui::GetFontSize();
    if (q.title.empty() || !ui::beginDialog(q.title.c_str(), em * 28.0f))
        return;
    text(kPale, q.text);
    ImGui::Spacing();
    if (ImGui::IsWindowAppearing())
        ImGui::SetKeyboardFocusHere();
    if (button(q.no.c_str(), ImVec2(em * 8.0f, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (s.active && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false)))
        ImGui::CloseCurrentPopup();
    ImGui::SameLine();
    if (button(q.yes.c_str(), ImVec2(em * 8.0f, 0)))
    {
        ImGui::CloseCurrentPopup();
        q.onYes();
    }
    ui::endDialog();
}
} // namespace

void draw(Setup &s)
{
    g_setup = &s;
    s.places.clear();
    s.focused.clear();
    const Page page = s.page;
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    // As in the launcher: in a large window a column in the middle.
    const float side = std::max(ImGui::GetStyle().WindowPadding.x, (vp->WorkSize.x - ImGui::GetFontSize() * 46.0f) * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(side, ImGui::GetFontSize() * 0.9f));
    ImGui::Begin("##setup", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImGui::PopStyleVar();
    const float em = ImGui::GetFontSize();
    drawBackground(vp->WorkPos, vp->WorkSize, em);
    drawTitle("PC port setup  -  alpha");
    ImGui::Spacing();

    static constexpr const char *kHeads[] = {"YOUR DISC IMAGE", "LICENCE", "FOLDER", "RENDERER", "ADD-ONS", "", "", "", "REMOVE THE PORT", "REMOVED"};
    const char *head = kHeads[static_cast<int>(page)];
    if (page == Page::Work)
        head = s.task == Task::Copy ? "INSTALLING" : s.task == Task::Remove ? "REMOVING" : "BUILDING THE GAME";
    else if (page == Page::Done)
        head = s.built ? "FINISHED" : "INSTALLED";
    else if (page == Page::Failed)
        head = s.stopped ? "STOPPED" : "SOMETHING WENT WRONG";
    headingText(head);
    ImGui::Spacing();

    const float high = em * 2.2f, below = high + ImGui::GetStyle().WindowPadding.y + (ui::hasSounds() ? em * 2.0f : em * 0.6f);
    ImGui::PushID(static_cast<int>(page));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild("page", ImVec2(0, std::max(em * 5.0f, ImGui::GetContentRegionAvail().y - below)), ImGuiChildFlags_NavFlattened);
    ImGui::PopStyleColor();
    if (s.framesOnPage == 0)
        ImGui::SetScrollY(0.0f);
    switch (page)
    {
    case Page::Disc: discPage(s); break;
    case Page::Licence: licencePage(s); break;
    case Page::Folder: folderPage(s); break;
    case Page::Renderers: renderersPage(s); break;
    case Page::AddOns: addOnsPage(s); break;
    case Page::Work: workPage(s); break;
    case Page::Done: donePage(s); break;
    case Page::Failed: failedPage(s); break;
    case Page::Remove: removePage(s); break;
    case Page::Removed: removedPage(s); break;
    }
    ImGui::EndChild();
    ImGui::PopID();

    // ---- the row at the bottom
    ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), ImGui::GetWindowHeight() - below));
    if (ui::hasSounds())
    {
        if (box("Menu sounds", &s.sounds))
            ui::sounds(s.sounds && !s.test);
    }
    ImGui::SetCursorPosY(std::max(ImGui::GetCursorPosY(), ImGui::GetWindowHeight() - high - em * 0.9f));
    const bool goes = page == Page::Licence || page == Page::Folder || page == Page::Renderers || page == Page::AddOns ||
                      (page == Page::Failed && s.failedTask != Task::Remove) || (page == Page::Disc && s.mode == Mode::Install && s.installed);
    const char *const leftWord = page == Page::Work ? (s.task == Task::Build ? "Stop" : "") : page == Page::Failed && s.failedTask == Task::Build ? "Another copy" : goes ? "Back" : "";
    const char *const closeWord = page == Page::Done || page == Page::Failed || (s.mode != Mode::Install || s.installed) ? "Close" : "Cancel";
    const char *const mainWord = page == Page::Disc       ? (s.mode == Mode::Install && !s.installed ? "NEXT" : "BUILD")
                                 : page == Page::Licence  ? "I AGREE"
                                 : page == Page::AddOns   ? "INSTALL"
                                 : page == Page::Work     ? ""
                                 : page == Page::Done     ? (s.built ? "PLAY" : "BUILD NOW")
                                 : page == Page::Failed   ? "TRY AGAIN"
                                 : page == Page::Remove   ? "REMOVE"
                                 : page == Page::Removed  ? "CLOSE"
                                                          : "NEXT";
    const bool can = page == Page::Disc ? s.copy && s.copy->usable && !s.reading.valid() : page == Page::Folder ? !s.checkingFolder.valid() && !s.folder.empty() : page == Page::Renderers ? s.pc.has_value() : true;
    const float mainFont = ImGui::GetStyle().FontSizeBase * (ui::on() ? 1.6f : 1.25f);
    ImGui::PushFont(g_gameFont, mainFont);
    const float mainW = *mainWord ? ImGui::CalcTextSize(mainWord).x + em * 2.0f : 0.0f;
    ImGui::PopFont();
    const bool close = page != Page::Removed && page != Page::Work;
    const float closeW = close ? em * 4.8f : 0.0f, gap = ImGui::GetStyle().ItemSpacing.x;
    bool goBack = false;
    if (*leftWord)
    {
        goBack = button(leftWord, ImVec2(ImGui::CalcTextSize(leftWord).x + em * 1.6f, high));
        if (page == Page::Work && s.framesOnPage == 0)
            ImGui::SetKeyboardFocusHere(-1);
        ImGui::SameLine();
    }
    const ImVec2 at = ImGui::GetCursorPos();
    ImGui::SetCursorPosY(at.y + (high - em * 1.25f) * 0.5f);
    ui::prompts(ImGui::GetCurrentContext()->NavInputSource == ImGuiInputSource_Gamepad, s.psNames, ImGui::GetContentRegionAvail().x - mainW - closeW - gap * 2.0f, false);
    ImGui::SetCursorPos(at);
    ImGui::SetCursorPosX(std::max(at.x, at.x + ImGui::GetContentRegionAvail().x - mainW - closeW - (mainW > 0 && close ? gap : 0.0f)));
    if (*mainWord)
    {
        const float solid = ui::on() ? 0.0f : 1.0f; // in the game's look a word in the mist, like the others
        ImGui::BeginDisabled(!can);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.09f, 0.33f, 0.70f, solid));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.12f, 0.46f, 0.82f, solid));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.18f, 0.58f, 0.90f, solid));
        ImGui::PushFont(g_gameFont, mainFont);
        // Enter or (A) right away goes on, as soon as that is possible. Not where it would delete something.
        if (can && !(page == Page::Remove) && (s.framesOnPage == 0 || !s.couldGoOn))
            ImGui::SetKeyboardFocusHere();
        const bool pressed = button(mainWord, ImVec2(mainW, high), true);
        ImGui::PopFont();
        ImGui::PopStyleColor(4);
        ImGui::EndDisabled();
        if (pressed)
            s.next();
        if (close)
            ImGui::SameLine();
    }
    if (!*mainWord && !close)
        ImGui::Dummy(ImVec2(0, 0)); // Dear ImGui wants something to stand where the cursor was put
    s.couldGoOn = can;
    if (close)
    {
        if (page == Page::Remove && s.framesOnPage == 0)
            ImGui::SetKeyboardFocusHere();
        if (button(closeWord, ImVec2(closeW, high)))
            s.wantClose();
    }
    if (goBack)
        s.back();
    else if (page == s.page && !s.question.ask && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) && !ImGui::IsAnyItemActive() && s.framesOnPage > 1 &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || (s.active && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))))
        s.back();
    drawQuestion(s);
    ImGui::End();
    if (page == s.page)
        ++s.framesOnPage;
}

// ---- the window ---------------------------------------------------------------------------------
bool run(HINSTANCE instance, int &exitCode)
{
    static Setup s; // the window procedure reaches it
    fs::path script;
    std::string source;
    int width = 760, height = 700; // for 96 dpi
    float scale = 0.0f;
    int count = 0;
    if (LPWSTR *args = CommandLineToArgvW(GetCommandLineW(), &count))
    {
        for (int i = 1; i < count; ++i)
        {
            const std::wstring a = args[i];
            const auto value = [&] { return i + 1 < count ? fs::path(args[++i]) : fs::path(); };
            if (a == L"--test") // the plain window
            {
                LocalFree(args);
                return false;
            }
            if (a == L"--source")
                source = toUtf8(value());
            else if (a == L"--install")
                s.mode = Mode::Install, s.installer = value();
            else if (a == L"--uninstall")
                s.mode = Mode::Remove, s.installer = value();
            else if (a == L"--folder")
                s.folder = toUtf8(value());
            else if (a == L"--licence")
                s.licenceFile = value();
            else if (a == L"--pc-check")
                s.pcCheck = value();
            else if (a == L"--space")
                s.needMb = std::wcstoull(value().c_str(), nullptr, 10);
            else if (a == L"--copy")
                s.copyMb = std::wcstoull(value().c_str(), nullptr, 10);
            else if (a == L"--script")
                script = value(), s.test = true;
            else if (a == L"--size")
                width = _wtoi(value().c_str()), height = _wtoi(value().c_str());
            else if (a == L"--scale")
                scale = static_cast<float>(_wtof(value().c_str()));
        }
        LocalFree(args);
    }
    // Without this window: MarkOfKri.nsi has pages for the setup and the uninstaller, setup_main.cpp has one for the build.
    const auto cannot = [&] {
        exitCode = kNoWindow;
        return s.mode != Mode::Build;
    };
    if (GetEnvironmentVariableW(L"MOK_TEST_NO_D3D11", nullptr, 0) != 0)
        return cannot();
    for (const wchar_t *dll : {L"d3d11.dll", L"dxgi.dll", L"d3dcompiler_47.dll"}) // loaded late, so a missing one is no crash
        if (!LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
            return cannot();

    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)))
        return cannot();
    if (!s.test)
        CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_taskbar));
    ImGui_ImplWin32_EnableDpiAwareness();
    POINT cursor = {};
    GetCursorPos(&cursor); // on the screen the player is using
    const HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    g_dpiScale = scale > 0.0f ? scale : ImGui_ImplWin32_GetDpiScaleForMonitor(monitor);
    g_anySize = s.test;
    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, wndProc, 0, 0, instance, nullptr, LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, L"MarkOfKriSetup", nullptr};
    const auto icon = [&](int cx, int cy) {
        return static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(cx), GetSystemMetrics(cy), LR_DEFAULTCOLOR));
    };
    wc.hIcon = icon(SM_CXICON, SM_CYICON);
    wc.hIconSm = icon(SM_CXSMICON, SM_CYSMICON);
    RegisterClassExW(&wc);
    MONITORINFO screen = {};
    screen.cbSize = sizeof(screen);
    GetMonitorInfoW(monitor, &screen);
    const RECT &work = screen.rcWork;
    const int w = s.test ? static_cast<int>(width * g_dpiScale) : std::min(static_cast<int>(width * g_dpiScale), static_cast<int>(work.right - work.left));
    const int h = s.test ? static_cast<int>(height * g_dpiScale) : std::min(static_cast<int>(height * g_dpiScale), static_cast<int>(work.bottom - work.top));
    g_keyFilter = [](HWND window, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_CLOSE)
        {
            s.wantClose();
            return true;
        }
        if (msg == WM_GETMINMAXINFO && s.test) // any size
        {
            reinterpret_cast<MINMAXINFO *>(lp)->ptMaxTrackSize = {8192, 8192};
            return true;
        }
        // While the window is moved or its menu is open, Windows does not come back to the loop below; the pictures go on.
        if (msg == WM_ENTERSIZEMOVE || msg == WM_ENTERMENULOOP)
            SetTimer(window, 1, 30, nullptr);
        if (msg == WM_EXITSIZEMOVE || msg == WM_EXITMENULOOP)
            KillTimer(window, 1);
        if (msg == WM_TIMER && wp == 1 && g_picture)
        {
            g_picture();
            return true;
        }
        if (msg == WM_DEVICECHANGE)
            s.psNames = playStationPad();
        if (msg == WM_DROPFILES)
        {
            wchar_t file[32768];
            const HDROP drop = reinterpret_cast<HDROP>(wp);
            if (s.page == Page::Disc && DragQueryFileW(drop, 0, file, static_cast<UINT>(std::size(file))))
                s.chooseDisc(toUtf8(fs::path(file)));
            DragFinish(drop);
            return true;
        }
        return false;
    };
    const HWND hwnd = CreateWindowExW(s.test ? WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW : 0, wc.lpszClassName, s.mode == Mode::Remove ? L"Mark of Kri - Uninstall" : L"Mark of Kri - Setup",
                                      WS_OVERLAPPEDWINDOW, work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2, w, h, nullptr, nullptr, instance, nullptr);
    const auto close = [&] {
        cleanupDevice();
        DestroyWindow(hwnd);
        MSG left; // the end of that window must not end the next one
        while (PeekMessageW(&left, nullptr, WM_QUIT, WM_QUIT, PM_REMOVE))
        {
        }
        UnregisterClassW(wc.lpszClassName, instance);
    };
    if (!hwnd || !createDevice(hwnd))
    {
        close();
        CoUninitialize();
        return cannot();
    }
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.ConfigErrorRecoveryEnableTooltip = s.test; // a box for programmers
    io.ConfigNavCursorVisibleAlways = true; // else Enter and (A) do nothing on the word a page begins with, until an arrow was pressed
    applyStyle(g_dpiScale);
    loadFonts();
    wchar_t windows[MAX_PATH] = {};
    GetWindowsDirectoryW(windows, MAX_PATH);
    if (const fs::path consolas = fs::path(windows) / "Fonts/consola.ttf"; GetFileAttributesW(consolas.c_str()) != INVALID_FILE_ATTRIBUTES)
        g_reading = io.Fonts->AddFontFromFileTTF(toUtf8(consolas).c_str(), 0.0f);
    ImGui_ImplWin32_Init(hwnd);
    if (!ImGui_ImplDX11_Init(g_device, g_context) || !ImGui_ImplDX11_CreateDeviceObjects())
    {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        close();
        CoUninitialize();
        return cannot();
    }

    s.hwnd = hwnd;
    s.psNames = playStationPad();
    if (s.mode == Mode::Build)
    {
        wchar_t exe[32768] = {};
        GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
        if (s.folder.empty() || !s.test)
            s.folder = toUtf8(fs::path(exe).parent_path());
        std::error_code ec;
        s.builtBefore = fs::exists(s.root() / "app/mok_game.dll", ec);
    }
    {
        // Offered at first; after that, what was chosen. One that was made and then deleted is not offered again by itself.
        const fs::path ini = s.root() / "setup.ini";
        const std::wstring chosen = iniValue(ini, L"state"), made = iniValue(ini, L"path");
        s.shortcutThere = !made.empty() && GetFileAttributesW(made.c_str()) != INVALID_FILE_ATTRIBUTES;
        s.shortcut = s.shortcutThere || chosen.empty() || chosen == L"wanted";
    }
    s.sounds = menuSoundsOf(s.root());
    ui::sounds(s.sounds && !s.test);
    if (s.mode == Mode::Remove)
        s.go(Page::Remove);
    if (s.mode == Mode::Install)
    {
        std::ifstream in(s.licenceFile, std::ios::binary);
        s.licence.assign(std::istreambuf_iterator<char>(in), {});
        std::erase(s.licence, '\r');
        s.checkingPc = std::async(std::launch::async, [exe = s.pcCheck] { testDelay(); return runPcCheck(exe); });
    }
    if (source.empty())
        source = toUtf8(imageOf(s.root()));
    s.chooseDisc(source); // for the look, also when removing

    DragAcceptFiles(hwnd, TRUE);
    if (!s.test)
    {
        ShowWindow(hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd);
        UpdateWindow(hwnd);
    }

    bool lost = false;
    Copy again; // the look once more, after the graphics driver was restarted
    std::future<Copy> relook;
    bool drawing = false;
    const auto picture = [&] {
        if (drawing)
            return true;
        drawing = true;
        struct End { bool &b; ~End() { b = false; } } end{drawing};
        s.poll(); // also while the window is covered or minimised
        if (s.quit)
            return false;
        if (lost || s.loseDevice)
        {
            s.loseDevice = false;
            lost = !newDevice(hwnd);
            if (lost) // the driver is not back yet
            {
                if (s.test)
                    s.note = "no device";
                Sleep(50);
                return true;
            }
            const std::string disc = s.disc;
            relook = std::async(std::launch::async, [disc] { return readCopy(fromUtf8(disc)); });
        }
        if (ready(relook))
        {
            again = relook.get();
            if (again.look.native)
                showGameLook(again.look);
        }
        if (g_occluded && !s.test && g_swapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED)
        {
            Sleep(10);
            return true;
        }
        g_occluded = false;
        followWindow();
        // Windows gives a controller to every program; while the player is in a game, it must not press anything here.
        s.active = s.test || GetForegroundWindow() == hwnd;
        s.active ? ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad : ImGui::GetIO().ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        if (s.beforeFrame)
            s.beforeFrame();
        ImGui::NewFrame();
        ui::frame(false);
        draw(s);
        drawFrame();
        if (s.afterFrame)
            s.afterFrame();
        const HRESULT hr = g_swapChain->Present(s.test ? 0 : 1, 0);
        g_occluded = hr == DXGI_STATUS_OCCLUDED;
        lost = hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET;
        return true;
    };
    g_picture = picture;
    const auto frame = [&] {
        // Nothing moves quickly here: 20 pictures a second leave the PC to the build. Input wakes it at once.
        if (!s.test && !ui::settling() && s.framesOnPage > 2)
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
                return false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (s.dialog) // it has a loop of its own
        {
            SetTimer(hwnd, 1, 30, nullptr);
            std::exchange(s.dialog, nullptr)();
            KillTimer(hwnd, 1);
        }
        return picture();
    };
    if (s.test)
        exitCode = runScript(s, script, frame);
    else
    {
        while (frame())
        {
        }
        exitCode = s.mode == Mode::Remove ? (s.removed ? 0 : 1) : s.mode == Mode::Install ? (s.installed ? 0 : 1) : 0;
    }
    if (s.starting.valid())
        s.program = s.starting.get();
    if (s.program)
        s.program->kill(); // a build ends with the window; copying goes on
    if (g_taskbar)
        g_taskbar->Release();
    g_keyFilter = nullptr;
    g_picture = nullptr;
    ui::stop();
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    close();
    // A thread may still wait for a sleeping drive or the check of the graphics drivers. It must not keep the window's program alive.
    fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exitCode));
    return true;
}
} // namespace moksetup
