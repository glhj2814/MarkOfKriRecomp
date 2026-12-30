// The setup's work without its window. See setup_work.h.
#include "setup_work.h"

#include <shellapi.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <thread>

using namespace mokl;

namespace moksetup
{
std::wstring quoted(std::wstring s)
{
    // A quote cannot be part of a Windows path; a backslash before the closing quote would hide it.
    s.erase(std::remove(s.begin(), s.end(), L'"'), s.end());
    if (!s.empty() && s.back() == L'\\')
        s += L'\\';
    return L"\"" + s + L"\"";
}

std::wstring eventValue(const std::string &json, const char *key)
{
    const std::string want = "\"" + std::string(key) + "\": ";
    size_t at = json.find(want);
    if (at == std::string::npos || (at += want.size()) >= json.size())
        return {};
    if (json[at] != '"')
        return fromUtf8(json.substr(at, json.find_first_of(",}", at) - at)).wstring();
    std::wstring out;
    for (size_t i = at + 1; i < json.size() && json[i] != '"'; ++i)
    {
        if (json[i] != '\\' || i + 1 >= json.size())
        {
            out += wchar_t(static_cast<unsigned char>(json[i]));
            continue;
        }
        const char c = json[++i];
        if (c == 'u' && i + 4 < json.size())
        {
            out += wchar_t(std::strtoul(json.substr(i + 1, 4).c_str(), nullptr, 16));
            i += 4;
        }
        else
            out += c == 'n' ? L'\n' : c == 't' ? L'\t' : wchar_t(c);
    }
    return out;
}

// ---- the player's copy of the game --------------------------------------------------------------
Copy readCopy(const fs::path &file)
{
    Copy c;
    try
    {
        std::error_code ec;
        if (fs::is_directory(file, ec))
        {
            c.message = "This is a folder. Choose the .iso disc image itself.";
            return c;
        }
        const uint64_t size = fs::file_size(file, ec);
        std::ifstream in(file, std::ios::binary);
        if (ec || !in)
        {
            c.message = "The file cannot be opened.";
            return c;
        }
        char head[4] = {};
        in.read(head, 4);
        if (std::string(head, 4) == "\x7f" "ELF")
        {
            std::string all;
            if (size <= (64u << 20))
            {
                in.seekg(0);
                all.assign(std::istreambuf_iterator<char>(in), {});
            }
            c.usable = sha256Hex(all.data(), all.size()) == markOfKriDisc().elfSha256;
            c.message = c.usable ? "This is only the program of the game. It is enough to build, but not to play: the levels, sound and movies are "
                                   "read from the disc image. The launcher will ask for it."
                                 : "This is not the unmodified SCUS_971.40 the port was made for. It needs The Mark of Kri, USA version (SCUS-97140).";
            return c;
        }
        in.close();
        const DiscResult r = checkDisc(file, markOfKriDisc());
        c.usable = c.playable = r.usable();
        c.message = r.message;
        if (c.usable)
            loadGameLook(file, c.look);
    }
    catch (const std::exception &)
    {
        c = {};
        c.message = "The file could not be read.";
    }
    return c;
}

// ---- the folder ---------------------------------------------------------------------------------
bool installedIn(const fs::path &folder)
{
    std::error_code ec;
    // Not only uninstall.exe: other programs have a file of that name.
    return fs::exists(folder / "uninstall.exe", ec) && fs::exists(folder / "MarkOfKri.ico", ec);
}

FolderCheck checkFolder(const std::string &text)
{
    FolderCheck r;
    std::error_code ec;
    const fs::path folder = fromUtf8(text);
    const std::wstring w = folder.wstring();
    const auto problem = [&](const std::string &s) { r.problem = s; return r; };
    if (w.size() < 4 || !std::iswalpha(w[0]) || w[1] != L':' || (w[2] != L'\\' && w[2] != L'/') || w.find_first_of(L"\"<>|?*:", 2) != std::wstring::npos)
        return problem("Give the whole name of a folder, such as C:\\Games\\Mark of Kri.");
    if (w.size() > 150)
        return problem("The name of this folder is too long. Choose a shorter one.");
    r.drive = toUtf8(fs::path(w.substr(0, 2)));
    if (fs::exists(folder, ec) && !fs::is_directory(folder, ec))
        return problem("This is a file, not a folder.");
    r.installed = installedIn(folder);
    // New, empty, an install of the port, or what its uninstaller left (saves, settings).
    if (fs::is_directory(folder, ec) && !fs::is_empty(folder, ec) && !r.installed && !fs::is_directory(folder / "data/original", ec) &&
        !fs::exists(folder / "data/pc_settings.ini", ec) && !fs::exists(folder / "app/launcher.ini", ec))
        return problem("This folder already contains other files. Choose an empty or a new folder.");
    fs::path there = folder;
    while (!fs::is_directory(there, ec) && there.has_relative_path())
        there = there.parent_path();
    if (!fs::is_directory(there, ec))
        return problem("There is no drive " + r.drive);
    const fs::path trial = there / (L"mok_setup_" + std::to_wstring(GetCurrentProcessId()) + L".tmp");
    if (!CreateDirectoryW(trial.c_str(), nullptr))
        return problem("Windows does not allow writing in this folder. Choose another one.");
    RemoveDirectoryW(trial.c_str());
    ULARGE_INTEGER bytes = {};
    if (GetDiskFreeSpaceExW(there.c_str(), &bytes, nullptr, nullptr))
        r.freeMb = bytes.QuadPart >> 20;
    return r;
}

Choices choicesFor(const fs::path &folder, const PcCheck &pc)
{
    Choices c;
    std::error_code ec;
    const fs::path file = folder / "data/pc_settings.ini";
    IniFile ini;
    const bool settings = fs::exists(file, ec) && ini.load(file);
    std::string error;
    addonsFromList("preset", c.addons, error);
    if (settings) // one without add-ons has them all
    {
        c.addons = {};
        for (const std::string &line : ini.lines())
            if (const size_t eq = line.find('='); eq != std::string::npos)
                c.addons.readLine(line.substr(0, eq), line.substr(eq + 1));
    }
    wchar_t set[256] = {};
    GetPrivateProfileStringW(L"renderers", L"set", L"", set, 256, (folder / "setup.ini").c_str());
    if (set[0])
    {
        c.renderers = mokrenderer::setOf(toUtf8(fs::path(set)));
        return c;
    }
    const int best = pc.known ? mokrenderer::find(pc.recommended) : mokrenderer::kD3D11;
    c.renderers = mokrenderer::bit(best);
    // An install from before the choice had both renderers: the one its settings name stays too.
    if (const int named = settings ? mokrenderer::find(ini.get("renderer").value_or("")) : -1; named >= 0 && mokrenderer::kRenderers[named].here && pc.usable(named))
        c.renderers |= mokrenderer::bit(named);
    return c;
}

std::string addonList(const mokaddon::State &addons)
{
    std::string list;
    for (int i = 0; i < mokaddon::kCount; ++i)
        if (addons.ticked[static_cast<size_t>(i)])
            list += (list.empty() ? "" : ",") + std::string(mokaddon::kAddons[i].id);
    return list.empty() ? "none" : list;
}

fs::path imageOf(const fs::path &folder)
{
    LauncherConfig cfg;
    std::error_code ec;
    return cfg.load(folder / "app/launcher.ini", folder / "app") && fs::is_regular_file(cfg.isoPath, ec) ? cfg.isoPath : fs::path();
}
bool menuSoundsOf(const fs::path &folder)
{
    LauncherConfig cfg;
    cfg.load(folder / "app/launcher.ini", folder / "app");
    return cfg.menuSounds;
}
void keepMenuSounds(const fs::path &folder, bool on)
{
    IniFile ini;
    const fs::path file = folder / "app/launcher.ini";
    if (!ini.load(file) || (ini.get("menu_sounds").value_or("1") != "0") == on)
        return;
    ini.set("menu_sounds", on ? "1" : "0");
    ini.save(file);
}

// ---- programs -----------------------------------------------------------------------------------
Program::~Program()
{
    if (m_process)
        CloseHandle(m_process);
    if (m_job)
        CloseHandle(m_job);
    if (m_desktop)
        CloseDesktop(m_desktop);
}

bool Program::start(std::wstring command, const fs::path &folder, bool together)
{
    SECURITY_ATTRIBUTES inherit = {sizeof(inherit), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &inherit, 0))
        return false;
    SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = write;
    std::wstring quiet = L"mok_setup_" + std::to_wstring(GetCurrentProcessId());
    if (!together && (m_desktop = CreateDesktopW(quiet.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr)) != nullptr)
        si.lpDesktop = quiet.data();
    PROCESS_INFORMATION pi = {};
    const BOOL ok = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                                   folder.empty() ? nullptr : folder.c_str(), &si, &pi);
    CloseHandle(write);
    if (!ok)
    {
        CloseHandle(read);
        return false;
    }
    if (together)
    {
        m_job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit = {};
        limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(m_job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
        AssignProcessToJobObject(m_job, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    m_process = pi.hProcess;
    m_pipe = std::make_shared<Pipe>();
    std::thread([read, pipe = m_pipe] {
        char buffer[4096];
        DWORD got = 0;
        while (ReadFile(read, buffer, sizeof(buffer), &got, nullptr) && got)
        {
            std::lock_guard lock(pipe->mutex);
            pipe->text.append(buffer, got);
        }
        CloseHandle(read);
        std::lock_guard lock(pipe->mutex);
        pipe->closed = true;
    }).detach();
    return true;
}

std::vector<std::string> Program::lines()
{
    std::vector<std::string> out;
    if (!m_pipe)
        return out;
    std::lock_guard lock(m_pipe->mutex);
    for (size_t end; (end = m_pipe->text.find('\n')) != std::string::npos; m_pipe->text.erase(0, end + 1))
        out.push_back(m_pipe->text.substr(0, end));
    return out;
}

bool Program::ended(unsigned long &code)
{
    if (!m_process || WaitForSingleObject(m_process, 0) != WAIT_OBJECT_0)
        return false;
    {
        std::lock_guard lock(m_pipe->mutex);
        if (m_job && !m_pipe->closed) // what it started still holds the pipe: end that too
        {
            TerminateJobObject(m_job, 1);
            return false;
        }
        if (m_pipe->text.find('\n') != std::string::npos)
            return false;
    }
    GetExitCodeProcess(m_process, &code);
    CloseHandle(m_process);
    if (m_job)
        CloseHandle(m_job);
    m_process = m_job = nullptr;
    return true;
}

unsigned long long Program::written() const
{
    IO_COUNTERS io = {};
    return m_process && GetProcessIoCounters(m_process, &io) ? io.WriteTransferCount : 0;
}

void Program::kill()
{
    if (m_job)
        TerminateJobObject(m_job, 1);
}

// ---- Windows ------------------------------------------------------------------------------------
bool playStationPad()
{
    UINT count = 0;
    GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST));
    std::vector<RAWINPUTDEVICELIST> all(count);
    if (count == 0 || (count = GetRawInputDeviceList(all.data(), &count, sizeof(RAWINPUTDEVICELIST))) == UINT(-1))
        return false;
    all.resize(count);
    return std::any_of(all.begin(), all.end(), [](const RAWINPUTDEVICELIST &d) {
        RID_DEVICE_INFO info = {};
        UINT size = info.cbSize = sizeof(info);
        return d.dwType == RIM_TYPEHID && GetRawInputDeviceInfoW(d.hDevice, RIDI_DEVICEINFO, &info, &size) != UINT(-1) && info.hid.dwVendorId == 0x054C &&
               info.hid.usUsagePage == 1 && (info.hid.usUsage == 4 || info.hid.usUsage == 5);
    });
}

void open(const fs::path &file, const std::wstring &with)
{
    if (with.empty())
        ShellExecuteW(nullptr, L"open", file.c_str(), nullptr, file.parent_path().c_str(), SW_SHOWNORMAL);
    else
        ShellExecuteW(nullptr, L"open", with.c_str(), quoted(file.wstring()).c_str(), nullptr, SW_SHOWNORMAL);
}
} // namespace moksetup
