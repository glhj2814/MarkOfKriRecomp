// Crash reports for the game and the launcher: one folder per crash, hang or lost graphics device, which the player can
// find and send. Nothing is uploaded. What is in a report and how to read one: docs/crash_reports.md.
//
// The same two files (mok_crash_report.h/.cpp) are in launcher/src and in ps2xRuntime/src/lib/Kernel; the launcher's are
// the master and audits/crash_logger/apply_crash.py copies them. They depend on nothing else in either program.
// All strings are UTF-8. Everything Windows-specific is in the .cpp; another system implements the same functions.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace mokcrash
{
    struct Options
    {
        const char *app = "The game";   // starts a sentence: "<app> stopped ..."
        const char *version = nullptr;  // nullptr: the first line of version.txt beside the program
        const char *directory = nullptr; // nullptr: crash_reports in the working folder
        const char *settings = nullptr; // text file copied into the report; nullptr: pc_settings.ini in the working folder
        bool captureOutput = false;     // keep the last output (stdout and stderr) in memory; it still goes where it went
        const char *testVariable = "MOK_CRASH_TEST"; // environment variable that forces a crash: <kind>[,<seconds>]
        bool watchdog = false;          // report hangs; needs setProbe and beat
    };
    void install(const Options &options) noexcept;
    void setDirectory(const char *directory, const char *settings) noexcept; // before anything else runs, or not at all

    // What the program knows about itself. describe and guestAddress run while the program is broken: read memory only,
    // take no locks, allocate nothing.
    struct Probe
    {
        void *user = nullptr;
        uint64_t (*gameProgress)(void *user) = nullptr; // changes whenever the game shows a new picture
        void (*describe)(void *user, char *out, size_t size) = nullptr; // "Name: value" lines
        // The PS2 address of the game function that starts at this address of this process; 0 = none.
        uint32_t (*guestAddress)(void *user, uintptr_t function) = nullptr;
    };
    void setProbe(const Probe &probe) noexcept; // call it on the thread that owns the window

    // Signs of life for the hang check. One relaxed add.
    enum Beat
    {
        kWindow, // the window thread finished a pass
        kLoading, // the game read from the disc
        kBeats
    };
    extern std::atomic<uint32_t> g_beats[kBeats];
    inline void beat(Beat b) noexcept { g_beats[b].fetch_add(1u, std::memory_order_relaxed); }

    // While one exists nothing counts as a hang (shaders compile).
    extern std::atomic<int> g_busy;
    struct Busy
    {
        Busy() noexcept { g_busy.fetch_add(1, std::memory_order_relaxed); }
        ~Busy() { g_busy.fetch_sub(1, std::memory_order_relaxed); }
        Busy(const Busy &) = delete;
        Busy &operator=(const Busy &) = delete;
    };

    void initThread(const char *name) noexcept;          // on the thread: a name, and stack kept back for a stack overflow
    void watchD3D11(void *device) noexcept;              // ID3D11Device: asked once a second whether it was removed
    void gpuLost(const char *what) noexcept;             // a report; the program goes on
    void caughtException(const char *where, const char *what) noexcept; // the program is about to end because of it
    // For the launcher: another program ended without a report of its own (what), and its output is in logFile.
    bool reportOther(const char *what, const char *program, const char *version, const char *logFile) noexcept;
    void log(const char *line) noexcept;                 // for programs without captureOutput
    void flushOutput() noexcept;                         // before _Exit: what was printed reaches its file
}
