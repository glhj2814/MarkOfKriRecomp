// MokPcCheck.exe: which renderer suits this PC? Prints JSON (ASCII) and ends. No window, no network, writes no file unless --out is given.
// The setup, mokbuild.py and the launcher run it. MOK_TEST_PC_CHECK, for their tests: a file to give out instead of checking, or
// "fail" to end with code 1 and no answer.
//   MokPcCheck [--out <file>] [--limit <milliseconds>] [--format json|ini]       exit code 0, or 2 for wrong use, 3 when --out cannot be written
#include "json.h"
#include "query.h"

#include <windows.h>

#include <fstream>
#include <iterator>

namespace
{
    bool write(const std::wstring &out, const std::string &text)
    {
        const HANDLE file = out.empty() ? GetStdHandle(STD_OUTPUT_HANDLE) : CreateFileW(out.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD done = 0;
        return file != INVALID_HANDLE_VALUE && WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &done, nullptr) && done == text.size();
    }
}

int wmain(int argc, wchar_t **argv)
{
    std::wstring probe, fault, out;
    unsigned limit = 15000;
    bool asIni = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring a = argv[i];
        if (i + 1 >= argc)
            return 2;
        const std::wstring v = argv[++i];
        if (a == L"--probe")
            probe = v;
        else if (a == L"--test-fault")
            fault = v;
        else if (a == L"--out")
            out = v;
        else if (a == L"--format" && (v == L"json" || v == L"ini"))
            asIni = v == L"ini";
        else if (a == L"--limit")
            limit = static_cast<unsigned>(_wtoi(v.c_str()));
        else
            return 2;
    }
    using namespace mokpc_check;
    if (!probe.empty())
        TerminateProcess(GetCurrentProcess(), static_cast<UINT>(runProbe(probe, fault))); // no driver clean-up, which could hang
    if (wchar_t test[1024]; GetEnvironmentVariableW(L"MOK_TEST_PC_CHECK", test, 1024) - 1u < 1023u)
    {
        std::ifstream in(test, std::ios::binary);
        const std::string answer((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return !answer.empty() && write(out, answer) ? 0 : 1;
    }
    const Facts facts = query(limit, fault);
    const Decision decision = decide(facts);
    const std::string text = asIni ? ini(facts, decision) : json(facts, decision);
    return write(out, text) || out.empty() ? 0 : 3;
}
