// Stand-in for ps2EntryRunner.exe used by the launcher self-test (never shipped).
// PS2X_GFX_SELFCHECK=1: prints what mokpc::shaderSelfCheck prints and exits 0.
// MOK_CRASH_TEST=<kind>: crashes like the game would and leaves a crash report.
// Otherwise writes its arguments and working directory to fake_args.txt in the working directory.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <windows.h>
#include "../src/mok_crash_report.h"

static std::string utf8(const std::wstring &w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1)
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

int wmain(int argc, wchar_t **argv)
{
    const char *sc = std::getenv("PS2X_GFX_SELFCHECK");
    const bool crash = std::getenv("MOK_CRASH_TEST") != nullptr;
    if (crash)
    {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX); // no error window
        mokcrash::Options o;
        o.captureOutput = true;
        mokcrash::install(o);
    }
    std::printf("fake runner\n");
    std::fflush(stdout);
    if (crash)
    {
        Sleep(20000); // the crash comes from a thread of the reports
        return 0;
    }
    if (sc && sc[0] == '1')
    {
        const char *fail = std::getenv("MOKL_FAKE_FAIL");
        const bool bad = fail && fail[0] == '1';
        const char *delay = std::getenv("MOKL_FAKE_DELAY_MS");
        if (delay)
            Sleep(static_cast<DWORD>(std::atoi(delay)));
        std::fprintf(stderr, "[graphics] SMAA shader ready\n[graphics] sharpening shader ready\n");
        std::fprintf(stderr, "[graphics] HDR mapping shader %s\n", bad ? "FAILED" : "ready");
        std::fprintf(stderr, "[graphics] self-check: %s\n", bad ? "SOME SHADERS FAILED" : "all shaders compiled");
        return 0;
    }
    std::ofstream o("fake_args.txt", std::ios::binary | std::ios::trunc);
    for (int i = 0; i < argc; ++i)
        o << "argv" << i << "=" << utf8(argv[i]) << "\n";
    o << "selfcheck=" << (sc ? sc : "0") << "\n";
    o << "cwd=" << utf8(std::filesystem::current_path().wstring()) << "\n";
    return 0;
}
