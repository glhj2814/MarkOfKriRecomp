#include "launcher_crash.h"
#include "launcher_sys.h"
#include "launcher_update.h"
#include "mok_crash_report.h"

#include <algorithm>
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
