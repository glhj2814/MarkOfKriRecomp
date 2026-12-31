// Mark of Kri launcher: crash reports of the game and of the launcher itself (mok_crash_report.h writes them).
#pragma once

#include "launcher_core.h"

#include <set>
#include <string>
#include <vector>

namespace mokl
{
struct CrashReport
{
    fs::path folder;     // holds report.txt and usually crash.dmp
    std::string name;    // its name: 2026-12-22_14-03-55
    std::string kind;    // "crash", "hang" or "graphics device lost"
    std::string what;    // what happened, one sentence
    std::string summary; // the top of report.txt, to paste into a message
    bool seen = false;   // the player has been told
};

fs::path crashReportsDir(const LauncherConfig &cfg); // <game folder>/crash_reports
std::vector<CrashReport> listCrashReports(const std::vector<fs::path> &dirs); // newest first
std::vector<CrashReport> listCrashReports(const LauncherConfig &cfg); // also where reports go when the game folder is read-only
void markCrashReportsSeen(const std::vector<CrashReport> &reports);
// What the exit code of a game that ended without a report means; "" when it is not an error.
std::string exitCodeProblem(unsigned long code);
// Heading and explanation for the message after a crash.
std::string crashHeading(const CrashReport &r);
// "Report on GitHub". The text is all that goes out, and the player sees it first: the summary without folders, Windows user name and
// computer name, short enough for a link. The link opens GitHub's form for a new issue with it; only the player can post it there.
std::string cleanSummary(const CrashReport &r); // the same text, whole: for the clipboard
std::string issueText(const CrashReport &r, bool *shortened = nullptr);
std::string issueUrl(const CrashReport &r);

// Crash report part of the self-test: lets the fake runner crash for real (launcher_crash.cpp).
int runCrashSelfTest(const fs::path &dir, const fs::path &fakeRunner, std::string &log);
} // namespace mokl
