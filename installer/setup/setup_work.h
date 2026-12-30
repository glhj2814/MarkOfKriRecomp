// The setup's work without its window: what the player chose, the folder, and the programs it starts.
#pragma once

#include "launcher_core.h"
#include "launcher_disc.h"
#include "launcher_look.h"
#include "launcher_renderers.h"

#include <windows.h>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace moksetup
{
namespace fs = std::filesystem;

std::wstring quoted(std::wstring text); // for a command line
// One value of a flat JSON object as json.dumps(..., ensure_ascii=True) writes it (mokbuild.py --json).
std::wstring eventValue(const std::string &json, const char *key);

// ---- the player's copy of the game
struct Copy
{
    bool usable = false, playable = false; // playable: a disc image, not only the program of the game
    std::string message;
    mokl::GameLook look; // of a disc image
};
Copy readCopy(const fs::path &file); // reads a few MB; not on the window's thread

// ---- the folder
bool installedIn(const fs::path &folder); // the port, also an install that stopped half way
struct FolderCheck
{
    std::string problem; // "" when the folder can be used
    bool installed = false;
    unsigned long long freeMb = 0;
    std::string drive;
};
FolderCheck checkFolder(const std::string &folder); // a sleeping drive takes its time: not on the window's thread

struct Choices
{
    unsigned renderers = 0u; // mokrenderer::bit
    mokaddon::State addons;
};
// Those of the install in that folder, else what is recommended and usual. As MarkOfKri.nsi does it for its own pages.
Choices choicesFor(const fs::path &folder, const mokl::PcCheck &pc);
std::string addonList(const mokaddon::State &addons); // for /ADDONS=
fs::path imageOf(const fs::path &folder);             // the disc image an install there uses, if it still exists
bool menuSoundsOf(const fs::path &folder);
void keepMenuSounds(const fs::path &folder, bool on); // in the launcher's settings, if there are any yet

// ---- programs. Every long piece of work is one of these, so the window never waits for it.
class Program
{
public:
    ~Program();
    // together: it ends with this program, and with it everything it started. Else it is a setup or an uninstaller with /S: NSIS
    // shows a small box of its own while it unpacks on a slow PC, also with /S, so it gets a desktop nobody sees.
    bool start(std::wstring command, const fs::path &folder, bool together);
    bool active() const { return m_process != nullptr; }
    bool ended(unsigned long &code);  // true once, after its last line was taken
    std::vector<std::string> lines(); // written since the last call
    unsigned long long written() const; // bytes
    void kill();

private:
    struct Pipe
    {
        std::mutex mutex;
        std::string text;
        bool closed = false;
    };
    std::shared_ptr<Pipe> m_pipe;
    HANDLE m_process = nullptr, m_job = nullptr;
    HDESK m_desktop = nullptr;
};

bool playStationPad(); // a controller of that kind is connected
void open(const fs::path &file, const std::wstring &with = {});
} // namespace moksetup
