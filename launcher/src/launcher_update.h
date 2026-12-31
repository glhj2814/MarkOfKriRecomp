// Mark of Kri launcher: update check against the project's GitHub Releases. It only reads the list;
// launcher_apply.h downloads and installs. No GUI.
#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace mokl
{
namespace fs = std::filesystem;

constexpr const char *kLauncherVersion = "0.1.3-alpha"; // used when the game has no version.txt
constexpr const char *kReleasesPage = "https://github.com/glhj2814/MarkOfKriRecomp/releases";

// First line of version.txt next to the game program, else kLauncherVersion.
std::string installedVersion(const fs::path &runnerExe);

bool isVersion(const std::string &v); // [v]N[.N...][-pre][+build]
// <0, 0, >0 as a is older than, equal to, newer than b (semantic version order).
int compareVersions(const std::string &a, const std::string &b);

struct ReleaseFile
{
    std::string name, url, sha256; // the checksum GitHub states, "" when it has none
    unsigned long long size = 0;
};
struct Release
{
    std::string tag, name, notes, url;
    std::vector<ReleaseFile> files;
    bool draft = false;
    bool prerelease = false;
};
// Parses the answer of GitHub's "list releases" API.
bool parseReleases(const std::string &json, std::vector<Release> &out, std::string &error);
// Highest version among the published releases with a version tag; nullptr when there is none.
const Release *newestRelease(const std::vector<Release> &releases);
// Only pages of this project are ever opened in the browser.
bool isProjectUrl(const std::string &url);

struct UpdateResult
{
    bool ok = false;        // the list was read
    bool available = false; // release is newer than the installed version
    bool none = false;      // no published release with a version number
    std::string error;
    Release release;
};
UpdateResult evaluateReleases(const std::string &json, const std::string &installed);

// The request, on a worker thread. The thread is left to finish on its own if the launcher closes.
class UpdateJob
{
public:
    void start(const std::string &installed);
    bool active() const { return m_state != nullptr; }
    bool done() const { return m_state && m_state->done.load(); }
    UpdateResult take(); // only when done()

private:
    struct State
    {
        UpdateResult result;
        std::atomic<bool> done{false};
    };
    std::shared_ptr<State> m_state;
};
} // namespace mokl
