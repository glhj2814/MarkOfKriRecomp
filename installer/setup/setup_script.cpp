// Tests: --script <file> uses the hidden window as a player would, line by line, and writes <file>.log.
//
//   input keys|pad|mouse       how `press` does it: real key messages, a simulated controller, a simulated mouse
//   press <label>              waits until it can be chosen, goes there with that input and chooses it; fails when it cannot be reached
//   key <name> [times]         up down left right enter esc pgup pgdn
//   pad <name> [times]         up down left right a b stick (the right one, down)
//   type <text>                into the field that is being edited
//   disc <file>, folder <dir>  as after "Browse..."
//   wait|expect page <name> | text <part> | focus <label> | gone <part> | look | closed    wait: up to a time given by `patience <seconds>`
//   smooth <seconds>           no pause between two pictures was longer since the last `smooth`. Time in which the whole program
//                              stood still is not counted: a second thread that does nothing but sleep notices it
//   shot <name>                <folder of the script>/<name>.bmp
//   pause <seconds>
//   close, lose                the window's X; the graphics driver is restarted
//   size <w> <h>
#include "setup_look.h"

#include "imgui_internal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <sstream>
#include <thread>

using namespace mokl;

namespace moksetup
{
int runScript(Setup &s, const fs::path &script, const std::function<bool()> &frame)
{
    static constexpr const char *kPages[] = {"disc", "licence", "folder", "renderers", "addons", "work", "done", "failed", "remove", "removed"};
    std::ofstream log(fs::path(script) += L".log", std::ios::binary | std::ios::trunc);
    std::ifstream in(script, std::ios::binary);
    int failures = in ? 0 : 1;
    bool open = true;
    double patience = 20.0, longest = 0.0;
    std::string input = "keys", shot, mouse;
    ImVec2 at;
    std::vector<std::pair<ImGuiKey, bool>> events;
    std::string everything; // the page's texts
    double longestAll = 0.0;
    static std::atomic<long long> still{0}; // microseconds
    static std::atomic<bool> watching{true};
    std::thread watch([] {
        for (auto before = Clock::now(); watching;)
        {
            Sleep(5);
            const auto now = Clock::now();
            if (const auto gap = std::chrono::duration_cast<std::chrono::microseconds>(now - before).count(); gap > 50000)
                still += gap;
            before = now;
        }
    });
    long long stillBefore = 0;
    const auto start = Clock::now();
    auto last = Clock::now();

    const auto say = [&](bool ok, const std::string &what) {
        char t[32];
        std::snprintf(t, sizeof(t), "%7.1f ", std::chrono::duration<double>(Clock::now() - start).count());
        log << t << (ok ? "PASS  " : "FAIL  ") << what << std::endl;
        failures += ok ? 0 : 1;
    };
    s.beforeFrame = [&] {
        ImGuiIO &io = ImGui::GetIO();
        if (input == "pad") // the backend found none
            io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        for (const auto &[key, down] : events)
            key == ImGuiKey_GamepadRStickDown ? io.AddKeyAnalogEvent(key, down, down ? 1.0f : 0.0f) : io.AddKeyEvent(key, down);
        events.clear();
        if (!mouse.empty())
            io.AddMousePosEvent(at.x, at.y);
        if (mouse == "down" || mouse == "up")
            io.AddMouseButtonEvent(0, mouse == "down");
        mouse.clear();
    };
    bool complained = false;
    s.afterFrame = [&] {
        if (ImGui::GetCurrentContext()->ErrorCountCurrentFrame > 0 && !complained)
            say(false, "Dear ImGui reports a mistake on page " + std::string(kPages[static_cast<int>(s.page)])), complained = true;
        if (!shot.empty())
            say(saveBackBuffer(script.parent_path() / (shot + ".bmp")), "picture " + shot);
        shot.clear();
    };
    const auto frames = [&](int n) {
        while (n-- > 0 && open)
        {
            open = frame();
            const auto now = Clock::now();
            const double gap = std::chrono::duration<double>(now - last).count();
            if (gap > 0.1)
                Sleep(30); // the other thread's turn to notice
            const long long all = still;
            longestAll = std::max(longestAll, gap);
            longest = std::max(longest, gap - static_cast<double>(all - stillBefore) * 1e-6);
            stillBefore = all;
            last = Clock::now();
        }
        everything = std::string(s.reading.valid() ? "Looking at the file\n" : "") + s.step + "\n" + s.detail + "\n" + s.hint + "\n" + s.note + "\n" + (s.copy ? s.copy->message : "") + "\n" + s.folderCheck.problem + "\n" + toUtf8(s.logFile) + "\n" + s.question.title + "\n";
        for (const std::string &m : s.messages)
            everything += m + "\n";
    };
    const auto key = [&](const std::string &name) {
        static constexpr struct { const char *name; UINT vk; bool extended; } kKeys[] = {{"up", VK_UP, true}, {"down", VK_DOWN, true}, {"left", VK_LEFT, true}, {"right", VK_RIGHT, true},
                                                                                         {"enter", VK_RETURN, false}, {"esc", VK_ESCAPE, false}, {"pgup", VK_PRIOR, true}, {"pgdn", VK_NEXT, true}};
        for (const auto &k : kKeys)
            if (name == k.name)
            {
                const LPARAM lp = 1 | (static_cast<LPARAM>(MapVirtualKeyW(k.vk, MAPVK_VK_TO_VSC)) << 16) | (k.extended ? 1 << 24 : 0);
                PostMessageW(s.hwnd, WM_KEYDOWN, k.vk, lp);
                frames(2);
                PostMessageW(s.hwnd, WM_KEYUP, k.vk, lp | static_cast<LPARAM>(0xC0000000u));
                frames(3);
            }
    };
    const auto pad = [&](const std::string &name) {
        static constexpr std::pair<const char *, ImGuiKey> kPad[] = {{"up", ImGuiKey_GamepadDpadUp}, {"down", ImGuiKey_GamepadDpadDown}, {"left", ImGuiKey_GamepadDpadLeft}, {"right", ImGuiKey_GamepadDpadRight},
                                                                     {"a", ImGuiKey_GamepadFaceDown}, {"b", ImGuiKey_GamepadFaceRight}, {"stick", ImGuiKey_GamepadRStickDown}};
        for (const auto &[n, k] : kPad)
            if (name == n)
            {
                events.push_back({k, true});
                frames(k == ImGuiKey_GamepadRStickDown ? 30 : 2);
                events.push_back({k, false});
                frames(3);
            }
    };
    const auto press = [&](const std::string &label) {
        frames(3);
        // As a player does: not before it is there and not grey.
        for (const auto from = Clock::now(); !s.places.count(label) && open && std::chrono::duration<double>(Clock::now() - from).count() < patience;)
            Sleep(10), frames(1);
        if (!s.places.count(label))
            return say(false, "\"" + label + "\" is not on this page, or stays grey");
        const auto middle = [&](const std::string &n) { const ImRect2 r = s.places[n]; return ImVec2((r.min.x + r.max.x) * 0.5f, (r.min.y + r.max.y) * 0.5f); };
        if (input == "mouse")
        {
            at = middle(label);
            mouse = "move";
            frames(4);
            mouse = "down";
            frames(2);
            mouse = "up";
            frames(3);
            return say(true, "clicked \"" + label + "\"");
        }
        std::string way;
        for (int tries = 0; tries < 80 && open && s.focused != label; ++tries)
        {
            const ImVec2 to = middle(label), from = s.focused.empty() ? ImVec2(to.x, to.y - 1.0f) : middle(s.focused);
            const float row = ImGui::GetFontSize() * 0.8f;
            // First the right row, then along it; now and then the other way, for where a straight line does not lead.
            const bool sideways = std::abs(to.y - from.y) < row || tries % 7 == 6;
            const char *step = sideways ? (to.x >= from.x ? "right" : "left") : to.y > from.y ? "down" : "up";
            way += step[0];
            input == "pad" ? pad(step) : key(step);
        }
        const bool there = s.focused == label;
        say(there, "\"" + label + "\" reached with " + input + " (" + way + ")" + (there ? "" : ", stands on \"" + s.focused + "\""));
        if (there)
            input == "pad" ? pad("a") : key("enter");
    };
    const auto holds = [&](const std::string &what, const std::string &arg) {
        return what == "page"    ? open && arg == kPages[static_cast<int>(s.page)]
               : what == "text"  ? everything.find(arg) != std::string::npos
               : what == "gone"  ? everything.find(arg) == std::string::npos
               : what == "look"  ? ui::on() // the game's
               : what == "focus" ? s.focused == arg
                                 : what == "closed" && !open;
    };

    static std::ofstream *crashLog = &log;
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS *e) -> LONG {
        *crashLog << "CRASH FAIL code " << std::hex << e->ExceptionRecord->ExceptionCode;
        void *stack[24];
        const USHORT n = CaptureStackBackTrace(0, 24, stack, nullptr);
        *crashLog << " at +" << reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress) - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) << ", stack";
        for (USHORT i = 0; i < n; ++i)
            *crashLog << " +" << reinterpret_cast<uintptr_t>(stack[i]) - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        *crashLog << std::endl;
        return EXCEPTION_CONTINUE_SEARCH;
    });
    log << "window visible: " << (IsWindowVisible(s.hwnd) ? "YES" : "no") << std::endl;
    failures += IsWindowVisible(s.hwnd) ? 1 : 0;
    frames(4);
    for (std::string line; std::getline(in, line);)
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::istringstream words(line);
        std::string command, rest;
        words >> command >> std::ws;
        std::getline(words, rest);
        if (command.empty() || command[0] == '#')
            continue;
        std::istringstream parts(rest);
        std::string first;
        int times = 1;
        parts >> first >> times;
        if (parts.fail())
            times = 1;
        if (command == "input")
            input = rest;
        else if (command == "patience")
            patience = std::atof(rest.c_str());
        else if (command == "press")
            press(rest);
        else if (command == "key" || command == "pad")
            for (int i = 0; i < times; ++i)
                command == "key" ? key(first) : pad(first);
        else if (command == "type")
        {
            for (const wchar_t c : fromUtf8(rest).wstring())
                PostMessageW(s.hwnd, WM_CHAR, c, 1), frames(1);
            frames(2);
        }
        else if (command == "disc")
            s.chooseDisc(rest), frames(3);
        else if (command == "folder")
            s.folder = rest, s.folderCheck = {}, frames(3);
        else if (command == "wait" || command == "expect")
        {
            std::istringstream two(rest);
            std::string what, arg;
            two >> what >> std::ws;
            std::getline(two, arg);
            frames(3);
            for (const auto from = Clock::now(); command == "wait" && !holds(what, arg) && open && std::chrono::duration<double>(Clock::now() - from).count() < patience;)
            {
                Sleep(10);
                frames(1);
            }
            const bool ok = holds(what, arg);
            say(ok, command + " " + rest + (ok ? "" : ": page " + std::string(kPages[static_cast<int>(s.page)]) + ", focus \"" + s.focused + "\", " + s.step + " / " + s.detail + " / " + s.hint));
        }
        else if (command == "smooth")
        {
            say(longest <= std::atof(rest.c_str()), "longest time between two pictures: " + std::to_string(longest) + " s, with pauses of the whole program " + std::to_string(longestAll) + " s");
            longest = longestAll = 0.0;
        }
        else if (command == "shot")
        {
            frames(12);
            shot = rest;
            frames(1);
        }
        else if (command == "pause")
            for (const auto from = Clock::now(); open && std::chrono::duration<double>(Clock::now() - from).count() < std::atof(rest.c_str());)
                Sleep(10), frames(1);
        else if (command == "close")
            PostMessageW(s.hwnd, WM_CLOSE, 0, 0), frames(3);
        else if (command == "lose")
            s.loseDevice = true, frames(3);
        else if (command == "size")
            SetWindowPos(s.hwnd, nullptr, 0, 0, static_cast<int>(std::atoi(first.c_str()) * g_dpiScale), static_cast<int>(times * g_dpiScale), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE), frames(3);
        else
            say(false, "unknown line: " + line);
    }
    watching = false;
    watch.join();
    log << failures << " failed" << std::endl;
    s.beforeFrame = s.afterFrame = nullptr;
    return failures ? 1 : 0;
}
} // namespace moksetup
