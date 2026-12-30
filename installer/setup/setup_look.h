// The setup's window in the launcher's look. It is made of the launcher's own parts (launcher_window.h, launcher_ui.h).
//
//   MokSetup.exe [--source <file>]    choose a copy and build, in the folder this program lies in
//   MokSetup.exe --install <setup.exe> --folder <dir> --licence <file> --pc-check <MokPcCheck.exe> --space <MB>
//                                     [--copy <MB>]  every page of the setup. The files are then put in place by "<setup.exe> /S ..."
//   MokSetup.exe --uninstall <uninstaller> --folder <dir>
//                                     the uninstaller's questions; then "<uninstaller> /S ... _?=<dir>"
// Exit code: 0 done, 1 cancelled before anything was done, 77 this window cannot be shown (MarkOfKri.nsi then shows its own pages).
//
// For tests; the window stays hidden and is silent:
//   --script <file>   does what the file says (setup_script.cpp) and writes <file>.log; exit code 0 = everything as expected
//   --size <w> <h>, --scale <factor>
// MOK_TEST_ENGINE (only with --script): another program instead of kit\mokbuild.py for the build.
// MOK_TEST_SLOW: seconds that every look at a file, a folder or the PC takes longer.
// MOK_TEST_NO_D3D11: as on a PC without Direct3D 11.
#pragma once

#include "setup_work.h"

#include "launcher_window.h"

#include <chrono>
#include <functional>

#include <future>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace moksetup
{
constexpr int kNoWindow = 77;
using Clock = std::chrono::steady_clock;

struct ImRect2 { ImVec2 min, max; };
enum class Mode { Build, Install, Remove };
enum class Page { Disc, Licence, Folder, Renderers, AddOns, Work, Done, Failed, Remove, Removed };
enum class Task { None, Copy, Build, Remove };

struct Question
{
    std::string title, text, yes, no;
    std::function<void()> onYes;
    bool ask = false; // opens with the next frame
};

struct Setup
{
    Mode mode = Mode::Build;
    Page page = Page::Disc;
    HWND hwnd = nullptr;
    bool test = false, quit = false;
    int framesOnPage = 0;
    bool couldGoOn = false;
    bool active = true; // in front, so that a controller is meant for it

    // given
    fs::path installer, licenceFile, pcCheck;
    unsigned long long needMb = 0, copyMb = 600; // copyMb: what the setup writes while it unpacks
    std::string licence;

    // chosen
    std::string disc, folder;
    std::optional<Copy> copy; // what is known about `disc`
    std::future<Copy> reading;
    Clock::time_point waitingSince{};
    std::string discRead; // the file `reading` looks at
    bool later = false; // install now, build another time
    bool shortcut = true, shortcutThere = false;
    std::future<FolderCheck> checkingFolder;
    FolderCheck folderCheck;
    bool spaceAccepted = false;
    std::string choicesOf; // the folder that `choices` belong to
    Choices choices;
    std::future<mokl::PcCheck> checkingPc;
    std::optional<mokl::PcCheck> pc;
    bool deleteSaves = false, deleteSettings = false, deleteReports = false;
    bool sounds = true;

    // work
    Task task = Task::None, failedTask = Task::None;
    int stepNow = 1;
    std::string errorText;
    std::unique_ptr<Program> program;
    std::future<std::unique_ptr<Program>> starting;
    std::pair<std::string, std::string> notStarted; // what to say then
    bool builtBefore = false, installed = false, removed = false, built = false, playable = false, stopped = false;
    std::string step, detail, hint, note; // on Failed: what happened, and what to do
    fs::path logFile;
    std::vector<std::string> messages;
    float done = 0.0f; // of everything, 0..1
    Clock::time_point begun, heard, compiling;
    float compilingFrom = -1.0f;
    bool psNames = false;
    Question question;

    // for the tests: where things are
    std::map<std::string, ImRect2> places;
    std::string focused;
    std::function<void()> beforeFrame, afterFrame;
    std::function<void()> dialog; // one of Windows' own, to be opened after this frame
    bool loseDevice = false; // as when the graphics driver is restarted

    void go(Page to);
    void chooseDisc(const std::string &file);
    void next(); // the bright word at the bottom right
    void back();
    void wantClose();
    void askStop();
    void startCopy();
    void startBuild();
    void startRemoval();
    void poll(); // once a frame: takes what the threads and programs have ready. Never waits.
    fs::path root() const { return mokl::fromUtf8(folder); }

private:
    void ask(std::string title, std::string text, std::string yes, std::string no, std::function<void()> onYes);
    void launch(std::wstring command, fs::path where, bool together, std::string what, std::string todo);
    void begin(Task what, const char *text);
    void fail(std::string what, std::string todo);
    void onEvent(const std::string &line);
    void onEnd(unsigned long code);
    void loadChoices();
};

void draw(Setup &s); // one frame's content

// Runs the window. False: it cannot be shown, or this start is for the plain window; that one goes on.
bool run(HINSTANCE instance, int &exitCode);

// setup_script.cpp. frame: draws one; false when the window was closed.
int runScript(Setup &s, const fs::path &script, const std::function<bool()> &frame);
} // namespace moksetup
