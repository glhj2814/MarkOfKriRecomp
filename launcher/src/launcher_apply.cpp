// Mark of Kri launcher: installs a new version. See launcher_apply.h.
#include "launcher_apply.h"

#include "launcher_core.h"

#include <windows.h>

#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "winhttp.lib")

namespace mokl
{
namespace
{
constexpr uint64_t kSmallest = 1u << 20, kLargest = 2ull << 30; // of a setup file
constexpr const wchar_t *kUpdating = L"MarkOfKriPcUpdater.Working";
// What the setup replaces. data\ (saves, settings) and logs\ are not in it.
constexpr const char *kFolders[] = {"app", "kit", "licenses"};
constexpr const char *kFiles[] = {"MarkOfKri.ico", "MokSetup.exe", "payload.json", "setup.ini", "uninstall.exe"};

bool isHash(const std::string &s)
{
    return s.size() == 64u && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) || (c >= 'a' && c <= 'f'); });
}

std::string firstLine(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    std::string line;
    std::getline(in, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
        line.pop_back();
    return line;
}
std::string contentOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
// The value of "name": "..." in a small JSON file of our own.
std::string valueOf(const std::string &json, const std::string &name)
{
    size_t at = json.find("\"" + name + "\"");
    if (at == std::string::npos || (at = json.find(':', at)) == std::string::npos || (at = json.find('"', at)) == std::string::npos)
        return {};
    const size_t end = json.find('"', at + 1u);
    return end == std::string::npos ? std::string() : json.substr(at + 1u, end - at - 1u);
}

struct Internet
{
    HINTERNET h = nullptr;
    ~Internet()
    {
        if (h)
            WinHttpCloseHandle(h);
    }
};

// GitHub answers with the address of its file server, which WinHTTP follows (never from https to http). No cookies, no
// credentials, a generic name for this program.
bool download(const std::string &url, const fs::path &to, uint64_t expected, std::atomic<uint64_t> &bytes, const std::atomic<bool> &stop, std::string &error)
{
    const auto failed = [&](const std::string &what) {
        error = what + " (error " + std::to_string(GetLastError()) + "). Check your internet connection and try again.";
        return false;
    };
    const std::string host = "https://github.com/";
    if (!isProjectUrl(url))
        return error = "The file is not from this project's page.", false;
    const std::wstring path = L"/" + fs::path(url.substr(host.size())).wstring();
    Internet session{WinHttpOpen(L"update-download", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (!session.h)
        return failed("The download could not start");
    WinHttpSetTimeouts(session.h, 10000, 10000, 10000, 30000);
    Internet connection{WinHttpConnect(session.h, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0)};
    Internet request{connection.h ? WinHttpOpenRequest(connection.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr};
    if (!request.h)
        return failed("GitHub could not be reached");
    DWORD disable = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    WinHttpSetOption(request.h, WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable));
    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(request.h, nullptr))
        return failed("GitHub could not be reached");
    DWORD status = 0, size = sizeof(status);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
    if (status != 200)
        return error = "GitHub answered with status " + std::to_string(status) + ". Try again later.", false;
    std::ofstream out(to, std::ios::binary | std::ios::trunc);
    std::vector<char> buffer(256u << 10);
    while (out && !stop)
    {
        DWORD n = 0;
        if (!WinHttpReadData(request.h, buffer.data(), static_cast<DWORD>(buffer.size()), &n))
            return failed("The download was cut off");
        if (n == 0)
            break;
        out.write(buffer.data(), n);
        if ((bytes += n) > expected)
            return error = "The file is larger than GitHub says it is, so it was not used.", false;
    }
    out.close();
    if (stop)
        return error.clear(), false;
    if (!out)
        return error = "The file could not be written. Check the free disk space.", false;
    return true;
}

// Stops the copy at the first file that cannot be read or written.
bool copyTree(const fs::path &from, const fs::path &to, std::string &error)
{
    std::error_code ec;
    if (!fs::exists(from, ec))
        return true;
    fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec)
        error = toUtf8(from.filename()) + ": " + ec.message();
    return !ec;
}
bool copyProgram(const fs::path &from, const fs::path &to, std::string &error)
{
    std::error_code ec;
    fs::create_directories(to, ec);
    for (const char *d : kFolders)
        if (!copyTree(from / d, to / d, error))
            return false;
    for (const char *f : kFiles)
        if (!copyTree(from / f, to / f, error))
            return false;
    return true;
}
bool sameSizes(const fs::path &a, const fs::path &b)
{
    std::error_code ec;
    for (fs::recursive_directory_iterator i(a, ec), end; !ec && i != end; i.increment(ec))
        if (i->is_regular_file(ec) && (fs::file_size(i->path(), ec) != fs::file_size(b / fs::relative(i->path(), a, ec), ec) || ec))
            return false;
    return !ec;
}

fs::path keptIn(const fs::path &install) { return updateFolder(install) / "old"; }
fs::path keptMark(const fs::path &install) { return updateFolder(install) / "old.txt"; } // written when the copy is whole

void dropCopy(const fs::path &install)
{
    std::error_code ec;
    fs::remove(keptMark(install), ec); // first: a copy that is half deleted must not count
    fs::remove_all(keptIn(install), ec);
}

// Every file as payload.json of the setup lists it: "app/x.dll": [size, "SHA-256"]. The renderer the player chose may have
// replaced the game program, so that one only has to be there.
std::string firstWrongFile(const fs::path &install)
{
    const std::string json = contentOf(install / "payload.json");
    size_t at = json.find("\"files\"");
    int files = 0;
    const auto quotedText = [&](std::string &out) {
        const size_t from = json.find('"', at), to = from == std::string::npos ? from : json.find('"', from + 1u);
        if (to == std::string::npos)
            return false;
        out = json.substr(from + 1u, to - from - 1u);
        at = to + 1u;
        return true;
    };
    if (at == std::string::npos)
        return "payload.json";
    at += 7u;
    for (std::string name, hash; quotedText(name); ++files)
    {
        const size_t open = json.find('[', at);
        if (open == std::string::npos)
            return "payload.json";
        const uint64_t size = std::strtoull(json.c_str() + open + 1u, nullptr, 10);
        if (!quotedText(hash) || !isHash(hash) || name.find("..") != std::string::npos)
            return "payload.json";
        std::error_code ec;
        const fs::path file = install / fromUtf8(name);
        const uint64_t is = fs::file_size(file, ec);
        if (ec || is == 0u || (name != "app/ps2EntryRunner.exe" && (is != size || sha256Of(file) != hash)))
            return name;
    }
    return files ? std::string() : "payload.json";
}

// Is what lies there now the new version, complete and with a game that fits it?
std::string whatIsMissing(const fs::path &install, const std::string &version, bool gameBefore)
{
    std::error_code ec;
    if (firstLine(install / "app" / "version.txt") != version)
        return "the new version was not installed";
    if (const std::string f = firstWrongFile(install); !f.empty())
        return "a file is missing or not the right one: " + f;
    if (gameBefore)
    {
        // mokbuild.py writes mok_game.json last. Its key is made from the kit: another kit, another key.
        const auto value = [&](const fs::path &where, const char *file, const char *name) { return valueOf(contentOf(where / file), name); };
        const std::string kit = value(install, "payload.json", "kit_id"), key = value(install, "app/mok_game.json", "key");
        const bool sameKit = kit == value(keptIn(install), "payload.json", "kit_id"), sameKey = key == value(keptIn(install), "app/mok_game.json", "key");
        if (!fs::exists(install / "app" / "mok_game.dll", ec) || kit.empty() || key.empty() || sameKit != sameKey)
            return "the game was not built for the new version";
    }
    return {};
}
} // namespace

fs::path updateFolder(const fs::path &install) { return install / "update"; }

bool findSetup(const Release &release, ReleaseFile &out, std::string &why)
{
    const std::string version = !release.tag.empty() && (release.tag[0] == 'v' || release.tag[0] == 'V') ? release.tag.substr(1) : release.tag;
    for (const ReleaseFile &f : release.files)
    {
        if (f.name != "MarkOfKri_Setup_" + version + ".exe")
            continue;
        ReleaseFile r = f;
        std::transform(r.sha256.begin(), r.sha256.end(), r.sha256.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (!isProjectUrl(r.url))
            return why = "Its setup file is not on this project's page.", false;
        if (!isHash(r.sha256))
            return why = "GitHub gives no checksum for its setup file, so it cannot be checked here.", false;
        if (r.size < kSmallest || r.size > kLargest)
            return why = "The size of its setup file cannot be right.", false;
        out = r;
        return true;
    }
    why = "It has no setup file with the expected name.";
    return false;
}

std::string sha256Of(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    BCRYPT_ALG_HANDLE provider = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!in || BCryptOpenAlgorithmProvider(&provider, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
        return {};
    bool ok = BCryptCreateHash(provider, &hash, nullptr, 0, nullptr, 0, 0) == 0;
    std::vector<char> buffer(1u << 20);
    while (ok && in)
    {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        ok = in.gcount() == 0 || BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()), static_cast<ULONG>(in.gcount()), 0) == 0;
    }
    ok = ok && in.eof();
    unsigned char d[32] = {};
    ok = ok && BCryptFinishHash(hash, d, sizeof(d), 0) == 0;
    if (hash)
        BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(provider, 0);
    std::string s;
    for (const unsigned char b : d)
    {
        s += "0123456789abcdef"[b >> 4];
        s += "0123456789abcdef"[b & 15];
    }
    return ok ? s : std::string();
}

bool acceptDownload(const fs::path &part, const ReleaseFile &file, const fs::path &as, std::string &error)
{
    std::error_code ec;
    if (fs::file_size(part, ec) != file.size || ec)
        error = "The download is not complete. Try again.";
    else if (sha256Of(part) != file.sha256)
        error = "The downloaded file is not the one that was published (its SHA-256 differs), so it was deleted. Try again later.";
    else
    {
        fs::rename(part, as, ec);
        if (!ec)
            return true;
        error = "The file could not be put in place: " + ec.message();
    }
    fs::remove(part, ec);
    return false;
}

void DownloadJob::start(const ReleaseFile &file, const fs::path &folder)
{
    if (active() && !done())
        return;
    m_state = std::make_shared<State>();
    m_state->file = file;
    std::thread([s = m_state, folder] {
        try
        {
            std::error_code ec;
            fs::create_directories(folder, ec);
            const fs::path as = folder / s->file.name, part = folder / (s->file.name + ".part");
            if (fs::exists(as, ec) && sha256Of(as) == s->file.sha256) // from an earlier try
                s->result = as, s->bytes = s->file.size;
            else if (fs::space(folder, ec).available < s->file.size + (64u << 20) && !ec)
                s->error = "There is not enough free disk space for the download.";
            else if (download(s->file.url, part, s->file.size, s->bytes, s->stop, s->error))
            {
                if (acceptDownload(part, s->file, as, s->error))
                    s->result = as;
            }
            else
                fs::remove(part, ec);
        }
        catch (const std::exception &e)
        {
            s->result.clear();
            s->error = std::string("The download failed: ") + e.what();
        }
        s->done = true;
    }).detach();
}
void DownloadJob::cancel()
{
    if (m_state)
        m_state->stop = true;
}
float DownloadJob::part() const { return m_state && m_state->file.size ? static_cast<float>(static_cast<double>(m_state->bytes) / static_cast<double>(m_state->file.size)) : 0.0f; }
fs::path DownloadJob::take(std::string &error)
{
    const std::shared_ptr<State> s = std::move(m_state);
    error = s ? s->error : std::string();
    return s ? s->result : fs::path();
}

bool oldVersionKept(const fs::path &install)
{
    std::error_code ec;
    return fs::exists(keptMark(install), ec) && fs::exists(keptIn(install) / "app", ec);
}

bool putOldVersionBack(const fs::path &install, std::string &error)
{
    std::error_code ec;
    if (!oldVersionKept(install))
        return error = "There is no copy of the old version.", false;
    // What the setup left is moved aside first: when a file is still in use, nothing has been lost yet.
    const fs::path away = updateFolder(install) / "failed";
    fs::remove_all(away, ec);
    fs::create_directories(away, ec);
    std::vector<const char *> moved;
    for (const char *d : kFolders)
    {
        if (!fs::exists(install / d, ec))
            continue;
        for (int tries = 0; tries < 20; ++tries) // a virus scanner may hold a new file for a moment
        {
            fs::rename(install / d, away / d, ec);
            if (!ec)
                break;
            Sleep(250);
        }
        if (ec)
        {
            error = std::string(d) + ": " + ec.message();
            for (const char *m : moved)
                fs::rename(away / m, install / m, ec);
            return false;
        }
        moved.push_back(d);
    }
    if (!copyProgram(keptIn(install), install, error)) // a copy again: the kept one stays until everything is back
        return false;
    fs::remove_all(away, ec);
    dropCopy(install);
    return true;
}

ApplyResult applyUpdate(const fs::path &setup, const std::string &sha256, const std::string &version, const fs::path &install, const std::function<int()> &runSetup)
{
    ApplyResult r;
    std::error_code ec;
    // Nobody can write to the file from here on, so what was checked is what runs.
    const HANDLE held = CreateFileW(setup.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    struct Close
    {
        HANDLE h;
        ~Close()
        {
            if (h != INVALID_HANDLE_VALUE)
                CloseHandle(h);
        }
    } close{held};
    if (held == INVALID_HANDLE_VALUE || !isHash(sha256) || sha256Of(setup) != sha256)
        return r.message = "The setup file is not the one that was published, so it was not started. Nothing was changed.", r;
    const bool gameBefore = fs::exists(install / "app" / "mok_game.dll", ec);
    std::string error;
    if (oldVersionKept(install)) // left by an update that was cut off: that one is the version that worked
        r.message.clear();
    else
    {
        dropCopy(install);
        if (!copyProgram(install, keptIn(install), error) || !sameSizes(keptIn(install), install))
        {
            dropCopy(install);
            return r.message = "The installed version could not be copied first, so nothing was changed. " + error, r;
        }
        std::ofstream(keptMark(install), std::ios::binary) << firstLine(install / "app" / "version.txt") << "\n";
        if (!oldVersionKept(install))
            return r.message = "The installed version could not be copied first, so nothing was changed.", r;
    }
    const int code = runSetup();
    const std::string missing = whatIsMissing(install, version, gameBefore);
    if (missing.empty())
    {
        dropCopy(install);
        r.updated = true;
        r.message = "Version " + version + " is installed.";
        return r;
    }
    const std::string old = firstLine(keptMark(install));
    const bool untouched = firstLine(install / "app" / "version.txt") == old && sameSizes(keptIn(install), install);
    if (untouched)
    {
        dropCopy(install);
        r.message = code == -1 ? "The setup could not be started. Nothing was changed." : "The update was not installed. Nothing was changed.";
        return r;
    }
    if (putOldVersionBack(install, error))
    {
        r.restored = true;
        r.message = "The update did not finish (" + missing + "). Your old version" + (old.empty() ? "" : " " + old) + " is back.";
        return r;
    }
    r.broken = true;
    r.message = "The update did not finish (" + missing + "), and the old version could not be put back (" + error +
                "). Close every program that uses the folder and start the launcher again, or run the setup once more. Saves are not affected.";
    return r;
}

namespace
{
std::wstring quoted(const std::wstring &s) { return L"\"" + s + L"\""; }

int runAndWait(std::wstring command, const fs::path &where)
{
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, where.c_str(), &si, &pi))
        return -1;
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}

// The entry in Windows' list of programs, after the old version was put back.
void stateVersion(const fs::path &install, const std::string &version)
{
    constexpr const wchar_t *kKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\MarkOfKriPort";
    wchar_t at[1024] = {};
    DWORD size = sizeof(at);
    if (RegGetValueW(HKEY_CURRENT_USER, kKey, L"InstallLocation", RRF_RT_REG_SZ, nullptr, at, &size) != ERROR_SUCCESS)
        return;
    std::error_code ec;
    const std::wstring v = fs::path(version).wstring();
    if (fs::equivalent(at, install, ec) && !v.empty())
        RegSetKeyValueW(HKEY_CURRENT_USER, kKey, L"DisplayVersion", REG_SZ, v.c_str(), static_cast<DWORD>((v.size() + 1u) * sizeof(wchar_t)));
}
} // namespace

namespace
{
bool startHelper(const fs::path &install, const std::wstring &arguments, std::string &error)
{
    std::wstring self(32768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size())));
    // Not from app\: that folder is replaced.
    const fs::path helper = updateFolder(install) / "MokUpdate.exe";
    std::error_code ec;
    fs::create_directories(updateFolder(install), ec);
    fs::copy_file(self, helper, fs::copy_options::overwrite_existing, ec);
    if (ec)
        return error = "The updater could not be put in place: " + ec.message(), false;
    std::wstring command = quoted(helper.wstring()) + L" " + arguments + L" " + quoted(install.wstring()) + L" " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, updateFolder(install).c_str(), &si, &pi))
        return error = "The updater could not be started. A virus scanner may be blocking it. Nothing was changed.", false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}
} // namespace

bool updating()
{
    const HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, kUpdating);
    if (h)
        CloseHandle(h);
    return h != nullptr;
}

bool startPuttingBack(const fs::path &install, std::string &error) { return startHelper(install, L"--old-version", error); }

bool startApplying(const fs::path &setup, const ReleaseFile &file, const std::string &version, const fs::path &install, std::string &error)
{
    return startHelper(install, L"--apply-update " + quoted(setup.wstring()) + L" " + fs::path(file.sha256).wstring() + L" " + quoted(fs::path(version).wstring()), error);
}

bool applyFromCommandLine(int argc, wchar_t **argv, int &exitCode)
{
    const std::wstring what = argc > 1 ? argv[1] : L"";
    const bool back = what == L"--old-version" && argc == 4;
    if (!back && !(what == L"--apply-update" && argc == 7))
        return false;
    const fs::path install = argv[argc - 2];
    const bool test = GetEnvironmentVariableW(L"MOK_TEST_DESKTOP", nullptr, 0) != 0u; // as in the installer
    if (const HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(_wtoi(argv[argc - 1])))) // the launcher
    {
        WaitForSingleObject(p, 30000);
        CloseHandle(p);
    }
    CreateMutexW(nullptr, FALSE, kUpdating); // until this program ends
    ApplyResult r;
    const fs::path setup = back ? fs::path() : fs::path(argv[2]);
    if (back)
    {
        std::string error;
        r.restored = putOldVersionBack(install, error);
        r.broken = !r.restored;
        r.message = r.restored ? "Your old version is back." : "The old version could not be put back (" + error + "). Close every program that uses the folder and try again. Saves are not affected.";
    }
    else
        r = applyUpdate(setup, toUtf8(fs::path(argv[3])), toUtf8(fs::path(argv[4])), install, [&] {
        // /D= must come last and without quotes (NSIS). The tests see no window.
        return runAndWait(quoted(setup.wstring()) + (test ? L" /S" : L"") + L" /D=" + install.wstring(), setup.parent_path());
    });
    if (r.restored && !test)
        stateVersion(install, firstLine(install / "app" / "version.txt"));
    std::ofstream(updateFolder(install) / "result.txt", std::ios::binary) << (r.updated ? "1 " : "0 ") << r.message << "\n";
    if (r.updated)
    {
        std::error_code ec;
        fs::remove(setup, ec);
    }
    if (test)
        ;
    else if (r.broken)
        MessageBoxW(nullptr, fromUtf8(r.message).wstring().c_str(), L"Mark of Kri (PC port)", MB_OK | MB_ICONWARNING);
    else
    {
        const fs::path launcher = install / "app" / "MarkOfKriLauncher.exe";
        std::wstring command = quoted(launcher.wstring());
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(launcher.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, launcher.parent_path().c_str(), &si, &pi))
        {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    exitCode = r.updated ? 0 : 1;
    return true;
}

int runApplySelfTest(const fs::path &dir, std::string &log)
{
    int failures = 0;
    const auto check = [&](bool ok, const std::string &what) {
        log += (ok ? "PASS  " : "FAIL  ") + what + "\n";
        failures += ok ? 0 : 1;
    };
    std::error_code ec;
    fs::remove_all(dir, ec);
    const auto write = [](const fs::path &p, const std::string &s) {
        std::error_code e;
        fs::create_directories(p.parent_path(), e);
        std::ofstream(p, std::ios::binary | std::ios::trunc) << s;
    };
    const fs::path in = dir / "Mark of Kri \xC3\x9C"; // read as the system reads it: any name will do
    const auto version = [&](const std::string &v, const std::string &kit, bool game) {
        write(in / "app/version.txt", v + "\n");
        write(in / "app/MarkOfKriLauncher.exe", "launcher " + v);
        write(in / "app/ps2EntryRunner.exe", "runner " + v);
        write(in / "kit/mokbuild.py", "kit " + v);
        write(in / "uninstall.exe", "remove " + v);
        std::string list;
        for (const char *f : {"app/version.txt", "app/MarkOfKriLauncher.exe", "app/ps2EntryRunner.exe", "kit/mokbuild.py"})
            list += std::string(list.empty() ? "" : ",") + "\n  \"" + f + "\": [\n   " + std::to_string(fs::file_size(in / f)) + ",\n   \"" + sha256Of(in / f) + "\"\n  ]";
        write(in / "payload.json", "{\n \"version\": \"" + v + "\",\n \"kit_id\": \"" + kit + "\",\n \"files\": {" + list + "\n }\n}");
        if (game)
        {
            write(in / "app/mok_game.dll", "game " + kit);
            write(in / "app/mok_game.json", "{\"key\": \"key " + kit + "\"}");
        }
    };
    const auto oldIsBack = [&] { return contentOf(in / "app/MarkOfKriLauncher.exe") == "launcher 1.0" && contentOf(in / "kit/mokbuild.py") == "kit 1.0" && contentOf(in / "app/mok_game.dll") == "game a" &&
                                        contentOf(in / "uninstall.exe") == "remove 1.0" && contentOf(in / "app/launcher.ini") == "mine" && !oldVersionKept(in); };
    const auto fresh = [&] {
        fs::remove_all(in, ec);
        version("1.0", "a", true);
        write(in / "app/launcher.ini", "mine");
        write(in / "data/original/mc0/save", "save");
    };
    const fs::path setup = updateFolder(in) / "setup.exe";
    fresh();
    write(setup, "abc");
    const std::string hash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"; // of "abc", FIPS 180-2
    check(sha256Of(setup) == hash && sha256Of(dir / "nothing").empty(), "SHA-256: the published example, and a file that is not there");

    Release r;
    r.tag = "v1.1-alpha";
    ReleaseFile good{"MarkOfKri_Setup_1.1-alpha.exe", "https://github.com/glhj2814/MarkOfKriRecomp/releases/download/v1.1-alpha/MarkOfKri_Setup_1.1-alpha.exe", hash, 70000000u}, f, found;
    std::string why;
    r.files = {{"notes.txt", good.url, hash, 5u}, good};
    check(findSetup(r, found, why) && found.name == good.name, "the setup file of a release is found");
    f = good, f.sha256.clear(), r.files = {f};
    check(!findSetup(r, found, why) && why.find("checksum") != std::string::npos, "no checksum: refused");
    f = good, f.url = "https://example.com/MarkOfKri_Setup_1.1-alpha.exe", r.files = {f};
    check(!findSetup(r, found, why), "a file from elsewhere: refused");
    f = good, f.name = "MarkOfKri_Setup_1.0-alpha.exe", r.files = {f};
    check(!findSetup(r, found, why), "a setup of another version: refused");

    ReleaseFile small{"s.exe", good.url, hash, 3u};
    write(dir / "s.part", "abc");
    check(acceptDownload(dir / "s.part", small, dir / "s.exe", why) && fs::exists(dir / "s.exe"), "download: the published file is taken");
    write(dir / "s.part", "abd");
    check(!acceptDownload(dir / "s.part", small, dir / "t.exe", why) && !fs::exists(dir / "s.part") && !fs::exists(dir / "t.exe"), "download: one changed letter, deleted");
    write(dir / "s.part", "ab");
    check(!acceptDownload(dir / "s.part", small, dir / "t.exe", why) && !fs::exists(dir / "t.exe"), "download: cut off, deleted");

    bool ran = false;
    ApplyResult a = applyUpdate(setup, std::string(64, '0'), "1.1", in, [&] { return ran = true, 0; });
    check(!ran && !a.updated && !a.message.empty() && contentOf(in / "app/version.txt") == "1.0\n", "a setup file that changed after the check is not started");
    a = applyUpdate(setup, hash, "1.1", in, [&] { return version("1.1", "b", true), 0; });
    check(a.updated && contentOf(in / "app/MarkOfKriLauncher.exe") == "launcher 1.1" && !fs::exists(updateFolder(in) / "old"), "a good update stays and the copy is gone");
    fresh(), write(setup, "abc");
    a = applyUpdate(setup, hash, "1.1", in, [] { return 1; });
    check(!a.updated && !a.restored && !a.broken && oldIsBack(), "cancelled in the setup: nothing changed");
    a = applyUpdate(setup, hash, "1.1", in, [&] {
        fs::remove_all(in / "kit"), fs::remove(in / "app/ps2EntryRunner.exe"), write(in / "app/version.txt", "1.1\n");
        return 8;
    });
    check(a.restored && !a.updated && oldIsBack() && contentOf(in / "app/ps2EntryRunner.exe") == "runner 1.0", "stopped half way: the old version is back");
    fresh(), write(setup, "abc");
    a = applyUpdate(setup, hash, "1.1", in, [&] { return version("1.1", "b", false), 0; });
    check(a.restored && oldIsBack(), "the game was not built again for the new version: the old one is back");
    a = applyUpdate(setup, hash, "1.1", in, [&] { return write(in / "app/new.dll", "x"), version("1.1", "b", false), 0; });
    check(a.restored && !fs::exists(in / "app/new.dll"), "no file of the new version is left between the old ones");
    a = applyUpdate(setup, hash, "1.1", in, [&] { return version("1.1", "a", false), 0; });
    check(a.updated && contentOf(in / "app/mok_game.dll") == "game a", "the built game fits the new version as well: nothing to build");
    fresh(), write(setup, "abc");
    a = applyUpdate(setup, hash, "1.1", in, [&] { return version("1.1", "b", true), write(in / "kit/mokbuild.py", "kit 1.0"), 8; });
    check(a.restored && oldIsBack(), "one old file between the new ones: noticed, the old version is back");
    // Cut off by a power failure: the next start offers the copy.
    fresh(), write(setup, "abc");
    std::string error;
    const auto stop = [] { throw 1; };
    try
    {
        applyUpdate(setup, hash, "1.1", in, [&]() -> int { fs::remove_all(in / "kit"); stop(); return 0; });
    }
    catch (int)
    {
    }
    check(oldVersionKept(in) && putOldVersionBack(in, error) && oldIsBack(), "cut off in the middle: the copy can be put back later");
    // A file in use.
    a = applyUpdate(setup, hash, "1.1", in, [&] {
        write(in / "app/version.txt", "1.1\n"), write(in / "kit/half", "x");
        const HANDLE h = CreateFileW((in / "app/ps2EntryRunner.exe").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        std::thread([h] { Sleep(1500), CloseHandle(h); }).detach();
        return 7;
    });
    check(a.restored && oldIsBack(), "a file in use for a moment: waited for, the old version is back");
    check(contentOf(in / "data/original/mc0/save") == "save", "the saves were never touched");
    return failures;
}
} // namespace mokl
