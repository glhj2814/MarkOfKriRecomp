// Mark of Kri launcher: mod list.
#include "launcher_mods.h"
#include "launcher_core.h"

#include <windows.h>

#include <algorithm>

namespace mokl
{
namespace
{
// Windows file names compare without case.
bool sameName(const std::string &a, const std::string &b)
{
    return CompareStringOrdinal(fromUtf8(a).c_str(), -1, fromUtf8(b).c_str(), -1, TRUE) == CSTR_EQUAL;
}
bool isArchive(const fs::path &p)
{
    const std::wstring ext = p.extension().wstring();
    return CompareStringOrdinal(ext.c_str(), -1, L".zip", -1, TRUE) == CSTR_EQUAL ||
           CompareStringOrdinal(ext.c_str(), -1, L".pak", -1, TRUE) == CSTR_EQUAL;
}
} // namespace

std::vector<ModEntry> scanMods(const fs::path &modsDir)
{
    std::vector<ModEntry> found;
    std::error_code ec;
    for (fs::directory_iterator it(modsDir, ec), end; !ec && it != end; it.increment(ec))
    {
        std::error_code e2;
        const bool folder = it->is_directory(e2);
        if (folder || (it->is_regular_file(e2) && isArchive(it->path())))
            found.push_back({toUtf8(it->path().filename()), false, true, folder});
    }
    std::sort(found.begin(), found.end(), [](const ModEntry &a, const ModEntry &b) { return a.name < b.name; });

    std::vector<ModEntry> out;
    IniFile list;
    list.load(modsDir / kModListFile);
    for (const std::string &line : list.lines())
    {
        // "on|name" or "off|name"; '|' cannot occur in a Windows file name.
        const size_t bar = line.find('|');
        if (bar == std::string::npos || (line.compare(0, bar, "on") != 0 && line.compare(0, bar, "off") != 0))
            continue;
        const std::string name = line.substr(bar + 1);
        if (name.empty() || std::any_of(out.begin(), out.end(), [&](const ModEntry &m) { return sameName(m.name, name); }))
            continue;
        ModEntry m{name, line.compare(0, bar, "on") == 0, false, false};
        const auto f = std::find_if(found.begin(), found.end(), [&](const ModEntry &x) { return sameName(x.name, name); });
        if (f != found.end())
        {
            m.name = f->name;
            m.present = true;
            m.folder = f->folder;
            found.erase(f);
        }
        out.push_back(m);
    }
    out.insert(out.end(), found.begin(), found.end());
    return out;
}

bool saveMods(const fs::path &modsDir, const std::vector<ModEntry> &mods)
{
    IniFile list;
    list.lines() = {"# Mark of Kri mods: on|name or off|name, one per line; the first line has the highest priority."};
    for (const ModEntry &m : mods)
        list.lines().push_back((m.enabled ? "on|" : "off|") + m.name);
    return list.save(modsDir / kModListFile);
}

bool moveMod(std::vector<ModEntry> &mods, size_t index, int delta)
{
    if (index >= mods.size() || (delta < 0 && index == 0) || (delta > 0 && index + 1 >= mods.size()) || delta == 0)
        return false;
    std::swap(mods[index], mods[delta < 0 ? index - 1 : index + 1]);
    return true;
}
} // namespace mokl
