#include "launcher_crash.h"
#include "launcher_sys.h"
#include "launcher_update.h"
#include "mok_crash_report.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace mokl
{
namespace
{
constexpr const char *kEndOfSummary = "---- end of summary ----";

std::string readText(const fs::path &p, size_t most)
{
    std::ifstream i(p, std::ios::binary);
    std::string s(most, '\0');
    i.read(s.data(), static_cast<std::streamsize>(most));
    s.resize(static_cast<size_t>(std::max<std::streamsize>(0, i.gcount())));
    std::erase(s, '\r');
    return s;
}
std::string lineValue(const std::string &text, const std::string &key)
{
    const size_t at = text.find("\n" + key + ": ");
    if (at == std::string::npos)
        return {};
    const size_t from = at + key.size() + 3;
    return text.substr(from, text.find('\n', from) - from);
}
bool isReportName(const std::string &n) // 2026-12-22_14-03-55, 2026-12-22_14-03-55_2
{
    if (n.size() < 19 || n[4] != '-' || n[7] != '-' || n[10] != '_' || n[13] != '-' || n[16] != '-')
        return false;
    return n.find_first_not_of("0123456789-_") == std::string::npos;
}

constexpr const char *kIssueForm = "https://github.com/glhj2814/MarkOfKriRecomp/issues/new";
constexpr size_t kLongestUrl = 2000; // Windows opens links of up to 2083 characters

std::string urlEncode(const std::string &s)
{
    std::string r;
    for (const unsigned char c : s)
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            r += static_cast<char>(c);
        else
        {
            char hex[4];
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            r += hex;
        }
    return r;
}

// Everything from the start of a path to the end of its line or its closing quote: a folder name can hold spaces.
std::string withoutPaths(const std::string &line)
{
    for (size_t i = 0; i + 1 < line.size(); ++i)
    {
        const bool drive = i + 2 < line.size() && std::isalpha(static_cast<unsigned char>(line[i])) && line[i + 1] == ':' &&
                           (line[i + 2] == '\\' || line[i + 2] == '/') && (i == 0 || !std::isalnum(static_cast<unsigned char>(line[i - 1])));
        const bool network = (line[i] == '\\' && line[i + 1] == '\\') || (line[i] == '/' && line[i + 1] == '/' && (i == 0 || line[i - 1] != ':'));
        const size_t variable = line[i] == '%' ? line.find('%', i + 1) : std::string::npos;
        const bool named = variable != std::string::npos && variable + 1 < line.size() && (line[variable + 1] == '\\' || line[variable + 1] == '/');
        if (!drive && !network && !named)
            continue;
        const char quote = i > 0 && (line[i - 1] == '"' || line[i - 1] == '\'') ? line[i - 1] : '\0';
        const size_t end = quote ? line.find(quote, i) : std::string::npos;
        return line.substr(0, i) + "<folder>" + (end == std::string::npos ? std::string() : withoutPaths(line.substr(end)));
    }
    return line;
}

void replaceName(std::string &s, const std::string &name, const std::string &with)
{
    if (name.size() < 3)
        return;
    const auto same = [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); };
    for (size_t from = 0;;)
    {
        const auto at = std::search(s.begin() + static_cast<std::ptrdiff_t>(from), s.end(), name.begin(), name.end(), same);
        if (at == s.end())
            return;
        from = static_cast<size_t>(at - s.begin());
        s.replace(from, name.size(), with);
        from += with.size(); // the new text may hold the name: an account called "user"
    }
}
std::string variableText(const wchar_t *name) // as UTF-8, like the report: an account name can be in any alphabet
{
    const wchar_t *v = _wgetenv(name);
    return v ? toUtf8(fs::path(v)) : "";
}
// A disc image named without its folder: from the start of its words to the ending.
std::string withoutDiscName(const std::string &line)
{
    std::string low = line;
    for (char &c : low)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (const char *ending : {".iso", ".bin", ".chd", ".cso", ".img", ".mdf", ".nrg"})
    {
        const size_t at = low.find(ending);
        const size_t end = at == std::string::npos ? at : at + 4;
        if (at == std::string::npos || (end < line.size() && std::isalnum(static_cast<unsigned char>(line[end]))))
            continue;
        size_t from = line.find_last_of("\"':=<>[", at);
        from = from == std::string::npos ? 0 : from + 1;
        while (from < at && line[from] == ' ')
            ++from;
        return line.substr(0, from) + "<disc image>" + withoutDiscName(line.substr(end));
    }
    return line;
}
std::string issueTitle(const CrashReport &r) { return r.kind == "hang" ? "Hang report" : r.kind == "graphics device lost" ? "Graphics card lost" : "Crash report"; }
} // namespace

fs::path crashReportsDir(const LauncherConfig &cfg) { return cfg.gameDir / "crash_reports"; }

std::vector<CrashReport> listCrashReports(const std::vector<fs::path> &dirs)
{
    std::vector<CrashReport> all;
    for (const fs::path &dir : dirs)
    {
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        {
            CrashReport r;
            r.folder = it->path();
            r.name = toUtf8(it->path().filename());
            std::error_code ignored;
            if (!isReportName(r.name) || !fs::is_regular_file(r.folder / "report.txt", ignored))
                continue;
            std::string text = readText(r.folder / "report.txt", 8192);
            if (text.rfind("\xEF\xBB\xBF", 0) == 0)
                text.erase(0, 3);
            r.summary = text.substr(0, text.find(kEndOfSummary));
            r.kind = lineValue(text, "Kind");
            r.what = lineValue(text, "What happened");
            r.seen = fs::exists(r.folder / "seen", ignored);
            all.push_back(std::move(r));
        }
    }
    std::sort(all.begin(), all.end(), [](const CrashReport &a, const CrashReport &b) { return a.name > b.name; });
    return all;
}

std::vector<CrashReport> listCrashReports(const LauncherConfig &cfg)
{
    std::vector<fs::path> dirs = {crashReportsDir(cfg)};
    if (const wchar_t *local = _wgetenv(L"LOCALAPPDATA"))
        dirs.push_back(fs::path(local) / "MarkOfKri" / "crash_reports");
    return listCrashReports(dirs);
}

void markCrashReportsSeen(const std::vector<CrashReport> &reports)
{
    for (const CrashReport &r : reports)
        if (!r.seen)
            std::ofstream(r.folder / "seen", std::ios::binary | std::ios::trunc);
}

std::string exitCodeProblem(unsigned long code)
{
    char hex[64];
    std::snprintf(hex, sizeof(hex), " (0x%08lX)", code);
    switch (code)
    {
    case 0:
    case 0xC000013Aul: // Ctrl+C, or its console was closed
    case 0x40010004ul: // Windows was shutting down
    case 0xC000026Bul:
        return {};
    case 1: return "it reported an error, or was ended from the Task Manager";
    case 0xC0000135ul: return std::string("a file it needs (.dll) is missing: install the game again") + hex;
    case 0xC0000139ul:
    case 0xC0000138ul: return std::string("one of its files (.dll) has the wrong version: install the game again") + hex;
    case 0xC000007Bul: return std::string("one of its files is damaged: install the game again") + hex;
    case 0xC0000142ul: return std::string("Windows could not start one of its files (.dll)") + hex;
    case 0xC000001Dul: return std::string("this PC's processor lacks an instruction the game needs (AVX2)") + hex;
    case 0xC0000005ul: return std::string("access violation") + hex;
    case 0xC00000FDul: return std::string("stack overflow") + hex;
    case 0xC0000374ul: return std::string("heap corruption") + hex;
    case 0xC0000409ul: return std::string("it or a driver found a serious error and ended it at once") + hex;
    default: return std::string("unexpected end, exit code ") + std::to_string(code) + hex;
    }
}

std::string crashHeading(const CrashReport &r)
{
    const bool launcher = r.what.rfind("The launcher", 0) == 0;
    if (r.kind == "hang")
        return "The game stopped responding.";
    if (r.kind == "graphics device lost")
        return "The graphics card stopped working for a moment.";
    return launcher ? "The launcher closed because of an error." : "The game closed because of an error.";
}

std::string cleanSummary(const CrashReport &r)
{
    std::string text;
    std::istringstream lines(r.summary);
    for (std::string line; std::getline(lines, line);)
    {
        line = withoutDiscName(withoutPaths(line));
        replaceName(line, variableText(L"USERNAME"), "<user>");
        replaceName(line, variableText(L"COMPUTERNAME"), "<computer>");
        text += line + "\n";
    }
    return text;
}

std::string issueText(const CrashReport &r, bool *shortened)
{
    const std::string start = "What I was doing: \n\n", cut = "(shortened)\n";
    if (shortened)
        *shortened = false;
    const size_t room = kLongestUrl - std::string(kIssueForm).size() - urlEncode(issueTitle(r)).size() - std::string("?title=&body=").size();
    std::string text = start;
    std::istringstream lines(cleanSummary(r));
    for (std::string line; std::getline(lines, line);)
    {
        if (urlEncode(text + line + "\n" + cut).size() > room)
        {
            if (shortened)
                *shortened = true;
            return text + cut;
        }
        text += line + "\n";
    }
    return text;
}
std::string issueUrl(const CrashReport &r) { return std::string(kIssueForm) + "?title=" + urlEncode(issueTitle(r)) + "&body=" + urlEncode(issueText(r)); }

int runCrashSelfTest(const fs::path &dir, const fs::path &fakeRunner, std::string &log)
{
    int failures = 0;
    const auto check = [&](bool ok, const std::string &what) {
        log += (ok ? "PASS  " : "FAIL  ") + what + "\n";
        failures += ok ? 0 : 1;
    };
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::vector<fs::path> where = {dir / "crash_reports"};

    check(listCrashReports(where).empty(), "no crash reports: empty list");
    check(exitCodeProblem(0).empty() && exitCodeProblem(0x40010004ul).empty() && !exitCodeProblem(1).empty() &&
              exitCodeProblem(0xC0000135ul).find(".dll") != std::string::npos,
          "exit codes explained");
    {
        const std::string userText = variableText(L"USERNAME"), pcText = variableText(L"COMPUTERNAME");
        const char *user = userText.empty() ? nullptr : userText.c_str(), *pc = pcText.empty() ? nullptr : pcText.c_str();
        CrashReport r;
        r.kind = "crash";
        r.summary = std::string("Version: 9.9\nDisc: \"D:\\My Games\\disc.iso\" ok\nFolder: C:/Games/Mark of Kri\nReport: %USERPROFILE%\\Desktop\\x\n") +
                    "Share: \\\\server\\stuff\nLoad: 50% of 100%\nRatio: 16:9 a:b\nBy " + (user ? user : "nobody") + " on " + (pc ? pc : "nothing") + "\n";
        const std::string t = issueText(r), u = issueUrl(r);
        check(t.find("Version: 9.9") != std::string::npos && t.find("50% of 100%") != std::string::npos && t.find("16:9 a:b") != std::string::npos,
              "issue text: the facts stay");
        check(t.find("\"<folder>\" ok") != std::string::npos && t.find("My Games") == std::string::npos && t.find("Mark of Kri") == std::string::npos &&
                  t.find("Desktop") == std::string::npos && t.find("server") == std::string::npos && t.find('\\') == std::string::npos,
              "issue text: no folders");
        check((!user || std::string(user).size() < 3 || t.find(user) == std::string::npos) && (!pc || std::string(pc).size() < 3 || t.find(pc) == std::string::npos),
              "issue text: no user or computer name");
        check(isProjectUrl(u) && u.find_first_of(" \"<>\n") == std::string::npos, "issue link: this project's page, encoded");
        for (const auto &[in, out] : std::vector<std::pair<std::string, std::string>>{
                 {"Disc: The Mark of Kri (USA).iso", "Disc: <disc image>"},
                 {"Disc: \"My game.ISO\" 4 GB", "Disc: \"<disc image>\" 4 GB"},
                 {"Disc: D:/Spiele/\xC3\x9C" "ber uns/Kri.iso", "Disc: <folder>"},
                 {"Disc: E:\\\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0\\Kri 1.iso", "Disc: <folder>"},
                 {"From //nas/my games/x", "From <folder>"},
                 {"See https://github.com/x", "See https://github.com/x"},
                 {"Module: x.isolated", "Module: x.isolated"},
                 {"Window: 1920x1080, HDR: off", "Window: 1920x1080, HDR: off"}})
        {
            CrashReport one;
            one.summary = in + "\n";
            check(cleanSummary(one) == out + "\n", "cleaned: " + out + (cleanSummary(one) == out + "\n" ? "" : " | got " + cleanSummary(one)));
        }
        _wputenv_s(L"MOK_TEST_NAME", L"J\u00F6rg \u0416");
        std::string foreign = "By J\xC3\xB6rg \xD0\x96.";
        replaceName(foreign, variableText(L"MOK_TEST_NAME"), "<user>");
        check(foreign == "By <user>.", "an account name in another alphabet");
        _wputenv_s(L"MOK_TEST_NAME", L"");
        check(urlEncode("a b&c=#\n\xC3\xA9%") == "a%20b%26c%3D%23%0A%C3%A9%25", "text encoded for a link");
        std::string named = "User, USER and user";
        replaceName(named, "user", "<user>");
        check(named == "<user>, <user> and <user>", "an account called user");
        for (int i = 0; i < 300; ++i)
            r.summary += "Line " + std::to_string(i) + ": \xC3\xA9\xC3\xA9 & more\n";
        bool shortened = false;
        issueText(r, &shortened);
        check(shortened && cleanSummary(r).find("Line 299") != std::string::npos && cleanSummary(r).find("My Games") == std::string::npos,
              "the whole text for the clipboard, cleaned the same way");
        check(issueUrl(r).size() <= kLongestUrl && issueText(r).find("(shortened)\n") != std::string::npos, "issue link: a long summary is shortened");
    }
    if (!fs::exists(fakeRunner))
    {
        log += "SKIP  crash tests (fake runner not found)\n";
        return failures;
    }
    const auto run = [&](const wchar_t *kind) {
        ChildProcess p;
        std::string error;
        if (!p.start(L"\"" + fakeRunner.wstring() + L"\"", dir, {{L"MOK_CRASH_TEST", kind}}, dir / "last_run.log", error) || !p.wait(40000))
        {
            log += "INFO  " + error + "\n";
            p.kill();
            return 0ul;
        }
        return p.exitCode();
    };
    unsigned long code = run(L"access");
    std::vector<CrashReport> list = listCrashReports(where);
    check(code == 0xC0000005ul && list.size() == 1, "a crash leaves one report and Windows' exit code");
    if (list.size() == 1)
    {
        const CrashReport &r = list[0];
        check(r.kind == "crash" && r.what.find("access violation") != std::string::npos && !r.seen, "kind and cause read from the report");
        check(crashHeading(r) == "The game closed because of an error." && r.summary.find("Build: ") != std::string::npos &&
                  r.summary.find("Windows: ") != std::string::npos && r.summary.find("end of summary") == std::string::npos,
              "summary to copy");
        check(fs::exists(r.folder / "crash.dmp"), "minidump beside it");
        const std::string text = readText(r.folder / "report.txt", 1 << 20);
        check(text.find("fake runner") != std::string::npos && text.find("== End of report ==") != std::string::npos,
              "the report has the last output and is complete");
        const char *home = std::getenv("USERPROFILE");
        check(!home || text.find(home) == std::string::npos, "the home folder is not in it");
        check(readText(dir / "last_run.log", 1 << 20).find("[crash] report: ") != std::string::npos, "the log says where the report is");
        markCrashReportsSeen(list);
        list = listCrashReports(where);
        check(list.size() == 1 && list[0].seen, "marked as seen");
    }
    code = run(L"stack");
    check(code == 0xC00000FDul && listCrashReports(where).size() == 2, "a stack overflow is reported too");

    // An end that no handler inside the program sees: the launcher writes the report.
    code = run(L"fastfail");
    check(code == 0xC0000409ul && listCrashReports(where).size() == 2, "an end without a report is recognized");
    mokcrash::setDirectory(toUtf8(where[0]).c_str(), nullptr);
    check(mokcrash::reportOther(exitCodeProblem(code).c_str(), toUtf8(fakeRunner).c_str(), "9.9", toUtf8(dir / "last_run.log").c_str()),
          "the launcher writes a short report");
    list = listCrashReports(where);
    check(list.size() == 3 && std::any_of(list.begin(), list.end(), [](const CrashReport &r) {
              return r.what.find("0xC0000409") != std::string::npos && r.summary.find("Version: 9.9") != std::string::npos &&
                     r.summary.find("mok_fake_runner.exe") != std::string::npos;
          }),
          "the short report names version and build of the game");

    // Only the newest ten are kept, and nothing else is touched.
    for (int i = 10; i < 22; ++i)
    {
        const fs::path old = where[0] / ("2001-01-01_00-00-" + std::to_string(i));
        fs::create_directories(old, ec);
        std::ofstream(old / "report.txt") << "x";
    }
    fs::create_directories(where[0] / "mine", ec);
    std::ofstream(where[0] / "2001-01-01_00-00-10" / "note.txt") << "the player's own file";
    run(L"abort");
    list = listCrashReports(where);
    check(list.size() == 10 && list[0].name > "2002" && list[3].name > "2002" && list[4].name == "2001-01-01_00-00-21", "the newest ten are kept");
    check(fs::exists(where[0] / "mine") && fs::exists(where[0] / "2001-01-01_00-00-10" / "note.txt"), "other files there are left alone");
    return failures;
}
} // namespace mokl
