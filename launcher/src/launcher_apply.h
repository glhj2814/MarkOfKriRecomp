// Mark of Kri launcher: installs a new version. The setup file of the release is downloaded, its SHA-256 compared with the one
// GitHub states for it, and a copy of the installed program put aside; then the setup runs as if the player had started it. When
// it does not finish, the copy is put back. Saves are never touched. No GUI.
#pragma once

#include "launcher_update.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace mokl
{
namespace fs = std::filesystem;

// The setup file among the files of a release. False, with the reason, when there is none that can be checked.
bool findSetup(const Release &release, ReleaseFile &out, std::string &why);
// Lower-case hex; "" when the file cannot be read.
std::string sha256Of(const fs::path &file);

fs::path updateFolder(const fs::path &install); // <install>\update: only the updater writes there

class DownloadJob
{
public:
    void start(const ReleaseFile &file, const fs::path &folder); // checks what was downloaded, too
    void cancel();
    bool active() const { return m_state != nullptr; }
    bool done() const { return m_state && m_state->done.load(); }
    float part() const; // 0 to 1
    // Only when done(). The checked file, or empty with `error` ("" when it was cancelled).
    fs::path take(std::string &error);

private:
    struct State
    {
        ReleaseFile file;
        fs::path result;
        std::string error;
        std::atomic<uint64_t> bytes{0};
        std::atomic<bool> stop{false}, done{false};
    };
    std::shared_ptr<State> m_state;
};
// The part after the download: a file of the wrong size or with another SHA-256 is deleted.
bool acceptDownload(const fs::path &part, const ReleaseFile &file, const fs::path &as, std::string &error);

// Starts a copy of this program that waits until this one has ended and then does applyUpdate().
bool startApplying(const fs::path &setup, const ReleaseFile &file, const std::string &version, const fs::path &install, std::string &error);

struct ApplyResult
{
    bool updated = false;
    bool restored = false; // the setup had changed something, and the old version is back
    bool broken = false;   // and that failed as well: the copy is still in update\old
    std::string message;
};
// runSetup: starts the setup and waits for it; its exit code, or -1.
ApplyResult applyUpdate(const fs::path &setup, const std::string &sha256, const std::string &version, const fs::path &install,
                        const std::function<int()> &runSetup);
bool startPuttingBack(const fs::path &install, std::string &error); // the same for putOldVersionBack()

bool updating(); // one of these is at work
// An update that was cut off, by a power failure for example: the copy is still there.
bool oldVersionKept(const fs::path &install);
bool putOldVersionBack(const fs::path &install, std::string &error);

// The copy that startApplying() and startPuttingBack() start: true when the command line asks for it.
bool applyFromCommandLine(int argc, wchar_t **argv, int &exitCode);
int runApplySelfTest(const fs::path &dir, std::string &log);
} // namespace mokl
