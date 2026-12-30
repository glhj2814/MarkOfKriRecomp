// Crash reports (mok_crash_report.h). Rules inside:
//   - the thread that crashed only wakes the reporter thread and waits; a stack overflow leaves room for no more
//   - until report.txt is complete nothing here uses the heap, the C++ library or a lock the program may hold
//   - what can hang or fail (minidump, names) comes last, and the crashed thread waits a limited time
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "mok_crash_report.h"

namespace mokcrash
{
    std::atomic<uint32_t> g_beats[kBeats] = {};
    std::atomic<int> g_busy{0};
}

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dbghelp.h>
#include <dxgi1_6.h>
#include <psapi.h>

#include <algorithm>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <eh.h>
#include <exception>
#include <fcntl.h>
#include <intrin.h>
#include <io.h>
#include <new>
#include <stdexcept>
#include <string>

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")

extern "C" void **__cdecl __current_exception(); // C runtime: what terminate() was called for

namespace mokcrash
{
namespace
{
    // -----------------------------------------------------------------------------------------
    // State, all of it static
    // -----------------------------------------------------------------------------------------
    enum class Kind
    {
        Crash,
        Abort,
        PureCall,
        InvalidParameter,
        Caught, // a C++ exception the program caught at its outermost level
        Hang,
        GpuLost,
        Other, // reportOther
    };
    struct Request
    {
        Kind kind = Kind::Crash;
        EXCEPTION_RECORD record{};
        CONTEXT context{};
        bool hasContext = false;
        DWORD thread = 0;
        char text[512] = {};
    };
    Request g_request;
    // reportOther: the other program, for g_request.
    wchar_t g_otherLog[1024] = L"";
    char g_otherVersion[64] = "";
    uintptr_t g_otherImage = 0;
    std::atomic<DWORD> g_owner{0};
    std::atomic<bool> g_fatalDone{false}, g_installed{false}, g_textDone{false};
    HANDLE g_go = nullptr, g_done = nullptr, g_monitorWake = nullptr;
    DWORD g_reporterThread = 0, g_monitorThread = 0;
    bool g_watchdog = false;
    ULONGLONG g_startTick = 0;

    char g_app[64] = "The game", g_version[64] = "unknown";
    wchar_t g_dir[1024] = L"", g_fallbackDir[1024] = L"", g_settings[1024] = L"";
    char g_user[256] = "", g_computer[256] = "", g_home[512] = ""; // to take them out of reports
    wchar_t g_userW[256] = L"", g_computerW[256] = L"";

    char g_facts[12 * 1024] = "";
    std::atomic<bool> g_factsReady{false};

    Probe g_probe;
    std::atomic<bool> g_hasProbe{false};
    DWORD g_windowThread = 0;
    std::atomic<ID3D11Device *> g_d3d11{nullptr};

    std::atomic<bool> g_gpuLostPending{false}, g_gpuLostDone{false};
    char g_gpuLostText[256] = "";

    // The last output.
    constexpr uint32_t kRingSize = 256u * 1024u;
    char g_ring[kRingSize];
    std::atomic<uint64_t> g_ringEnd{0};
    SRWLOCK g_ringLock = SRWLOCK_INIT; // writers only; a report reads without it
    struct Tee // one for both streams, or one each when they go to different places
    {
        HANDLE read = nullptr, out = nullptr, thread = nullptr;
        std::atomic<HANDLE> write{nullptr};
        DWORD threadId = 0;
        std::atomic<uint32_t> marks{0}; // kMark bytes read
        char buffer[16 * 1024];
        size_t matched = 0; // watchLine
    };
    constexpr char kMark = 1; // written by a report to learn when everything before it has been read; never passed on
    Tee g_tee[2];
    int g_savedOut = -1, g_savedErr = -1;

    // The last C++ exceptions thrown, with where: by the time one is caught or ends the program its stack may be gone.
    struct Thrown
    {
        std::atomic<uint32_t> order{0};
        DWORD thread = 0;
        const char *type = nullptr;
        char message[160] = {};
        void *frames[32] = {};
        USHORT count = 0;
    };
    Thrown g_thrown[8];
    std::atomic<uint32_t> g_throwCount{0};

    void ringWrite(const char *data, size_t n)
    {
        AcquireSRWLockExclusive(&g_ringLock);
        uint64_t end = g_ringEnd.load(std::memory_order_relaxed);
        for (size_t i = 0; i < n; ++i)
            g_ring[(end + i) % kRingSize] = data[i];
        g_ringEnd.store(end + n, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_ringLock);
    }

    // Whatever the address. Not for stacks of other threads: touching a guard page changes it (copyStack looks first).
    bool safeRead(const void *from, void *to, size_t n)
    {
        __try
        {
            std::memcpy(to, from, n);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }
    bool safeString(const char *from, char *to, size_t size)
    {
        size_t i = 0;
        for (; i + 1 < size; ++i)
            if (!safeRead(from + i, to + i, 1) || !to[i])
                break;
        to[i] = 0;
        return i != 0;
    }

    // -----------------------------------------------------------------------------------------
    // Taking private things out of a line
    // -----------------------------------------------------------------------------------------
    char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
    bool sameText(const char *a, const char *b, size_t n)
    {
        for (size_t i = 0; i < n; ++i)
            if (!a[i] || lower(a[i]) != lower(b[i]))
                return false;
        return true;
    }
    bool wordChar(char c)
    {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (c & 0x80);
    }
    bool slash(char c) { return c == '\\' || c == '/'; }

    size_t matchPath(const char *s, const char *path) // '/' and doubled '\' count as '\'
    {
        const char *p = s;
        for (; *path; ++path)
        {
            if (slash(*path))
            {
                if (!slash(*p))
                    return 0;
                while (slash(*p))
                    ++p;
            }
            else if (lower(*p++) != lower(*path))
                return 0;
        }
        return wordChar(*p) ? 0 : static_cast<size_t>(p - s);
    }
    size_t matchIPv4(const char *s)
    {
        const char *p = s;
        for (int part = 0; part < 4; ++part)
        {
            int v = 0, digits = 0;
            while (*p >= '0' && *p <= '9' && digits < 4)
                v = v * 10 + (*p++ - '0'), ++digits;
            if (!digits || digits > 3 || v > 255 || (part < 3 && *p++ != '.'))
                return 0;
        }
        return *p == '.' || wordChar(*p) ? 0 : static_cast<size_t>(p - s);
    }
    size_t matchEmail(const char *s)
    {
        const char *p = s;
        const auto part = [](char c) { return wordChar(c) || c == '.' || c == '-' || c == '+' || c == '%'; };
        while (part(*p))
            ++p;
        if (p == s || *p != '@')
            return 0;
        const char *host = ++p;
        bool dot = false;
        while (part(*p))
            dot |= *p++ == '.' && p - 1 > host && wordChar(*p);
        return dot ? static_cast<size_t>(p - s) : 0;
    }
    size_t matchSecret(const char *s) // "token=...": the length up to the value
    {
        for (const char *w : {"token", "password", "passwd", "secret", "api_key", "apikey", "authorization", "bearer"})
        {
            const size_t n = std::strlen(w);
            if (!sameText(s, w, n))
                continue;
            const char *p = s + n;
            const char *start = p;
            while (*p == ' ' || *p == '=' || *p == ':' || *p == '"')
                ++p;
            if (p != start && *p && (std::memchr(start, '=', p - start) || std::memchr(start, ':', p - start) || !std::strcmp(w, "bearer")))
                return static_cast<size_t>(p - s);
        }
        return 0;
    }
    // A name that is also a word of this game or of Windows is only taken out of paths.
    bool commonWord(const char *w)
    {
        for (const char *c : {"mark", "kri", "of", "the", "game", "user", "users", "admin", "windows", "intel", "nvidia", "amd", "pc", "default", "public"})
            if (std::strlen(c) == std::strlen(w) && sameText(w, c, std::strlen(c)))
                return true;
        return false;
    }

    void sanitize(const char *in, char *out, size_t size)
    {
        size_t n = 0;
        const char *s = in;
        const auto put = [&](const char *t) {
            while (*t && n + 1 < size)
                out[n++] = *t++;
        };
        const size_t userLen = std::strlen(g_user), computerLen = std::strlen(g_computer);
        const bool userWord = userLen >= 3 && !commonWord(g_user), computerWord = computerLen >= 3 && !commonWord(g_computer);
        while (*s && n + 1 < size)
        {
            const bool start = s == in || !wordChar(s[-1]);
            if (start)
            {
                size_t m = 0;
                if (g_home[0] && (m = matchPath(s, g_home)) != 0)
                {
                    put("%USERPROFILE%");
                    s += m;
                    continue;
                }
                if (sameText(s, "users", 5) && slash(s[5]) && s != in && slash(s[-1])) // any other home folder, or its short name
                {
                    put("Users\\<user>");
                    s += 5;
                    while (slash(*s))
                        ++s;
                    while (*s && !slash(*s) && *s != '"' && *s != '\n')
                        ++s;
                    continue;
                }
                const bool inPath = (s != in && slash(s[-1]));
                if (userLen && (userWord || inPath) && sameText(s, g_user, userLen) && !wordChar(s[userLen]))
                {
                    put("<user>");
                    s += userLen;
                    continue;
                }
                if (computerLen && (computerWord || inPath) && sameText(s, g_computer, computerLen) && !wordChar(s[computerLen]))
                {
                    put("<computer>");
                    s += computerLen;
                    continue;
                }
                if (*s >= '0' && *s <= '9' && (s == in || s[-1] != '.') && !(s - in >= 7 && sameText(s - 7, "driver ", 7)) && (m = matchIPv4(s)) != 0)
                {
                    put("<address>");
                    s += m;
                    continue;
                }
                if ((m = matchEmail(s)) != 0)
                {
                    put("<e-mail>");
                    s += m;
                    continue;
                }
                if ((m = matchSecret(s)) != 0)
                {
                    while (m-- && n + 1 < size)
                        out[n++] = *s++;
                    put("<removed>");
                    while (*s && *s != '\n' && *s != ' ' && *s != '"')
                        ++s;
                    continue;
                }
            }
            const char c = *s++;
            if (static_cast<unsigned char>(c) >= 0x20 || c == '\n' || c == '\t')
                out[n++] = c;
        }
        out[n] = 0;
    }

    // -----------------------------------------------------------------------------------------
    // Writing report.txt (reporter thread only)
    // -----------------------------------------------------------------------------------------
    HANDLE g_file = INVALID_HANDLE_VALUE;
    char g_outBuffer[32 * 1024];
    size_t g_outUsed = 0;
    wchar_t g_reportDir[1200] = L"";

    void flushFile()
    {
        DWORD n = 0;
        if (g_outUsed && g_file != INVALID_HANDLE_VALUE)
            WriteFile(g_file, g_outBuffer, static_cast<DWORD>(g_outUsed), &n, nullptr);
        g_outUsed = 0;
    }
    void putRaw(const char *s)
    {
        for (; *s; ++s)
        {
            if (g_outUsed + 2 > sizeof(g_outBuffer))
                flushFile();
            if (*s == '\n')
                g_outBuffer[g_outUsed++] = '\r';
            g_outBuffer[g_outUsed++] = *s;
        }
    }
    void putClean(const char *s) // one line or less
    {
        static char clean[6 * 1024];
        sanitize(s, clean, sizeof(clean));
        putRaw(clean);
    }
    void print(const char *format, ...)
    {
        static char text[4 * 1024];
        va_list args;
        va_start(args, format);
        std::vsnprintf(text, sizeof(text), format, args);
        va_end(args);
        putClean(text);
    }
    void section(const char *title)
    {
        putRaw("\n== ");
        putRaw(title);
        putRaw(" ==\n");
        flushFile(); // what is there stays, whatever happens next
    }
    void narrow(const wchar_t *w, char *out, size_t size)
    {
        const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, static_cast<int>(size), nullptr, nullptr);
        if (n <= 0)
            out[0] = 0;
    }
    void widen(const char *s, wchar_t *out, size_t size)
    {
        if (MultiByteToWideChar(CP_UTF8, 0, s, -1, out, static_cast<int>(size)) <= 0)
            out[0] = 0;
    }

    // -----------------------------------------------------------------------------------------
    // Modules and addresses
    // -----------------------------------------------------------------------------------------
    struct Module
    {
        uintptr_t base = 0;
        uint32_t size = 0, stamp = 0;
        char name[96] = {}, id[48] = {}, pdb[96] = {};
        bool ours = false; // beside the program: its own code
        bool used = false;
    };
    Module g_modules[256];
    int g_moduleCount = 0;
    uintptr_t g_exeBase = 0;

    using NtQueryVirtualMemoryFn = LONG(NTAPI *)(HANDLE, void *, int, void *, SIZE_T, SIZE_T *);
    NtQueryVirtualMemoryFn g_queryMemory = nullptr;
    bool mappedName(uintptr_t base, wchar_t *out, size_t size) // GetMappedFileName without the heap
    {
        alignas(16) static unsigned char buffer[2200];
        SIZE_T got = 0;
        constexpr int kMemoryMappedFilenameInformation = 2;
        if (!g_queryMemory || g_queryMemory(GetCurrentProcess(), reinterpret_cast<void *>(base), kMemoryMappedFilenameInformation, buffer, sizeof(buffer), &got) < 0)
            return false;
        struct Text
        {
            USHORT length, capacity;
            wchar_t *text;
        };
        const Text *t = reinterpret_cast<const Text *>(buffer);
        const size_t n = std::min<size_t>(t->length / 2u, size - 1);
        std::memcpy(out, t->text, n * sizeof(wchar_t));
        out[n] = 0;
        return n != 0;
    }

    // No loader lock: the memory map and the module's own headers.
    Module *moduleOf(uintptr_t address)
    {
        for (int i = 0; i < g_moduleCount; ++i)
            if (address - g_modules[i].base < g_modules[i].size)
                return &g_modules[i];
        MEMORY_BASIC_INFORMATION mem{};
        if (!VirtualQuery(reinterpret_cast<void *>(address), &mem, sizeof(mem)) || mem.Type != MEM_IMAGE || g_moduleCount >= 256)
            return nullptr;
        const uintptr_t base = reinterpret_cast<uintptr_t>(mem.AllocationBase);
        IMAGE_DOS_HEADER dos{};
        IMAGE_NT_HEADERS64 nt{};
        if (!safeRead(reinterpret_cast<void *>(base), &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
            !safeRead(reinterpret_cast<void *>(base + dos.e_lfanew), &nt, sizeof(nt)) || nt.Signature != IMAGE_NT_SIGNATURE)
            return nullptr;
        Module &m = g_modules[g_moduleCount++];
        m = Module{};
        m.base = base;
        m.size = nt.OptionalHeader.SizeOfImage;
        m.stamp = nt.FileHeader.TimeDateStamp;
        static wchar_t path[1024], exe[1024];
        if (mappedName(base, path, 1024))
        {
            const wchar_t *slashAt = std::wcsrchr(path, L'\\');
            narrow(slashAt ? slashAt + 1 : path, m.name, sizeof(m.name));
            if (mappedName(g_exeBase, exe, 1024))
            {
                const wchar_t *exeSlash = std::wcsrchr(exe, L'\\');
                m.ours = base == g_exeBase || (slashAt && exeSlash && slashAt - path == exeSlash - exe && !std::wcsncmp(path, exe, slashAt - path));
            }
        }
        if (!m.name[0])
            std::snprintf(m.name, sizeof(m.name), "module_%llx", static_cast<unsigned long long>(base));
        // Build id: what the linker writes into both the program and its .pdb.
        const IMAGE_DATA_DIRECTORY &d = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
        for (uint32_t at = 0; at + sizeof(IMAGE_DEBUG_DIRECTORY) <= d.Size && at < 640; at += sizeof(IMAGE_DEBUG_DIRECTORY))
        {
            IMAGE_DEBUG_DIRECTORY dbg{};
            struct
            {
                uint32_t magic;
                GUID guid;
                uint32_t age;
            } cv{};
            if (!safeRead(reinterpret_cast<void *>(base + d.VirtualAddress + at), &dbg, sizeof(dbg)) || dbg.Type != IMAGE_DEBUG_TYPE_CODEVIEW ||
                !safeRead(reinterpret_cast<void *>(base + dbg.AddressOfRawData), &cv, sizeof(cv)) || cv.magic != 0x53445352u)
                continue;
            const GUID &g = cv.guid;
            std::snprintf(m.id, sizeof(m.id), "%08lX%04X%04X%02X%02X%02X%02X%02X%02X%02X%02X-%u", g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1],
                          g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7], cv.age);
            static char full[512];
            safeString(reinterpret_cast<const char *>(base + dbg.AddressOfRawData + 24), full, sizeof(full));
            const char *last = full;
            for (const char *p = full; *p; ++p)
                if (slash(*p))
                    last = p + 1;
            std::snprintf(m.pdb, sizeof(m.pdb), "%s", last);
        }
        if (!m.id[0]) // no .pdb was made: the time stamp or content hash still tells builds apart
            std::snprintf(m.id, sizeof(m.id), "%08X%X", m.stamp, m.size);
        return &m;
    }

    uintptr_t functionStart(uintptr_t pc)
    {
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(pc, &base, nullptr);
        for (int i = 0; fn && i < 32; ++i) // parts of a split function lead to its beginning
        {
            unsigned char header[4] = {};
            const uintptr_t info = base + (fn->UnwindData & ~1u);
            if (!safeRead(reinterpret_cast<void *>(info), header, 4))
                return 0;
            if (!((header[0] >> 3) & UNW_FLAG_CHAININFO))
                return base + fn->BeginAddress;
            fn = reinterpret_cast<PRUNTIME_FUNCTION>(info + 4u + ((header[2] + 1u) & ~1u) * 2u);
        }
        return 0;
    }

    // Windows' own functions have public names: the nearest export says enough (KiUserExceptionDispatcher).
    void exportName(const Module &m, uintptr_t address, char *out, size_t size)
    {
        out[0] = 0;
        IMAGE_DOS_HEADER dos{};
        IMAGE_NT_HEADERS64 nt{};
        IMAGE_EXPORT_DIRECTORY dir{};
        if (!safeRead(reinterpret_cast<void *>(m.base), &dos, sizeof(dos)) || !safeRead(reinterpret_cast<void *>(m.base + dos.e_lfanew), &nt, sizeof(nt)))
            return;
        const IMAGE_DATA_DIRECTORY &d = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        if (!d.Size || !safeRead(reinterpret_cast<void *>(m.base + d.VirtualAddress), &dir, sizeof(dir)))
            return;
        const uint32_t rva = static_cast<uint32_t>(address - m.base);
        const auto *names = reinterpret_cast<const uint32_t *>(m.base + dir.AddressOfNames);
        const auto *ordinals = reinterpret_cast<const uint16_t *>(m.base + dir.AddressOfNameOrdinals);
        const auto *functions = reinterpret_cast<const uint32_t *>(m.base + dir.AddressOfFunctions);
        uint32_t best = 0, bestName = 0;
        __try
        {
            for (uint32_t i = 0; i < dir.NumberOfNames; ++i)
            {
                const uint32_t f = functions[ordinals[i]];
                if (f <= rva && f > best)
                    best = f, bestName = names[i];
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return;
        }
        if (best && rva - best < 0x4000u && functionStart(address) == m.base + best)
            safeString(reinterpret_cast<const char *>(m.base + bestName), out, size);
    }

    void printAddress(uintptr_t pc, bool returnAddress)
    {
        const uintptr_t at = returnAddress && pc ? pc - 1u : pc;
        Module *m = moduleOf(at);
        if (!m)
        {
            print("0x%llX (not in any module)", static_cast<unsigned long long>(pc));
            return;
        }
        m->used = true;
        print("%s+0x%llX", m->name, static_cast<unsigned long long>(pc - m->base));
        if (m->ours && g_hasProbe.load() && g_probe.guestAddress)
        {
            uint32_t guest = 0;
            const uintptr_t start = functionStart(at);
            __try
            {
                guest = start ? g_probe.guestAddress(g_probe.user, start) : 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
            if (guest)
                print("  game function 0x%06X", guest);
        }
        else if (!m->ours)
        {
            static char name[128];
            exportName(*m, at, name, sizeof(name));
            if (name[0])
                print("  %s", name);
        }
    }

    // -----------------------------------------------------------------------------------------
    // Call chains
    // -----------------------------------------------------------------------------------------
    constexpr size_t kStackCopy = 4u * 1024u * 1024u; // some game functions use over 1 MB each
    uint8_t *g_stackCopy = nullptr;
    constexpr int kFirst = 64, kLast = 64;
    struct Chain
    {
        uintptr_t first[kFirst];
        uintptr_t last[kLast]; // ring
        uint32_t count;
        bool cut;
    };
    Chain g_chain;

    size_t copyStack(uintptr_t from, size_t want)
    {
        size_t done = 0;
        while (done < want)
        {
            MEMORY_BASIC_INFORMATION mem{};
            const uintptr_t at = from + done;
            if (!VirtualQuery(reinterpret_cast<void *>(at), &mem, sizeof(mem)) || mem.State != MEM_COMMIT || (mem.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                break;
            const size_t n = std::min<size_t>(want - done, reinterpret_cast<uintptr_t>(mem.BaseAddress) + mem.RegionSize - at);
            SIZE_T got = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void *>(at), g_stackCopy + done, n, &got) || !got)
                break;
            done += got;
        }
        return done;
    }
    DWORD64 *savedRegister(CONTEXT &c, int i)
    {
        DWORD64 *const r[] = {&c.Rsp, &c.Rbp, &c.Rbx, &c.Rsi, &c.Rdi, &c.R12, &c.R13, &c.R14, &c.R15};
        return r[i];
    }
    void rebase(CONTEXT &c, uintptr_t from, size_t size, uintptr_t to)
    {
        for (int i = 0; i < 9; ++i)
            if (*savedRegister(c, i) - from < size)
                *savedRegister(c, i) += to - from;
    }
    bool step(CONTEXT &c)
    {
        __try
        {
            DWORD64 base = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
            if (!fn) // a function without a frame, or a jump to nowhere: the return address is on top
            {
                c.Rip = *reinterpret_cast<DWORD64 *>(c.Rsp);
                c.Rsp += 8u;
            }
            else
            {
                void *data = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, fn, &c, &data, &frame, nullptr);
            }
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }
    // Unwinds in a copy of the stack. `still`: the thread waits, so deeper parts can be fetched on the way.
    void unwind(CONTEXT c, size_t copied, uintptr_t from, bool still)
    {
        const uintptr_t copy = reinterpret_cast<uintptr_t>(g_stackCopy);
        g_chain.count = 0;
        g_chain.cut = false;
        rebase(c, from, copied, copy);
        while (g_chain.count < 2'000'000u)
        {
            if (!c.Rip && g_chain.count)
                break;
            if (g_chain.count < kFirst)
                g_chain.first[g_chain.count] = c.Rip;
            g_chain.last[g_chain.count % kLast] = c.Rip;
            ++g_chain.count;
            const uintptr_t used = c.Rsp - copy;
            if (used + 8u > copied)
                break;
            if (still && copied == kStackCopy && used > kStackCopy / 2)
            {
                const uintptr_t next = from + used;
                rebase(c, copy, copied, from);
                from = next;
                copied = copyStack(from, kStackCopy);
                rebase(c, from, copied, copy);
                if (copied < 8u)
                    break;
            }
            const uintptr_t before = c.Rsp;
            const DWORD64 pc = c.Rip;
            if (!step(c) || c.Rsp <= before)
                break;
            if (c.Rsp - copy >= copied)
            {
                g_chain.cut = copied == kStackCopy || c.Rip != 0;
                break;
            }
            rebase(c, from, copied, copy);
            if (c.Rip && c.Rip == pc && c.Rsp == before)
                break;
        }
    }
    void printChain(uint32_t most, const char *indent)
    {
        const uint32_t n = g_chain.count;
        const uint32_t head = std::min<uint32_t>(n, most < kFirst ? most : kFirst);
        for (uint32_t i = 0; i < head; ++i)
        {
            print("%s#%-3u ", indent, i);
            printAddress(g_chain.first[i], i != 0);
            putRaw("\n");
        }
        uint32_t tail = std::min<uint32_t>(n - head, most > kFirst ? kLast : 0u);
        if (n - head > tail)
            print("%s... %u more\n", indent, n - head - tail);
        for (uint32_t i = n - tail; i < n; ++i)
        {
            print("%s#%-3u ", indent, i);
            printAddress(g_chain.last[i % kLast], true);
            putRaw("\n");
        }
        if (g_chain.cut)
            print("%s(the rest of the stack was not read)\n", indent);
    }

    using NtGetNextThreadFn = LONG(NTAPI *)(HANDLE, HANDLE, ACCESS_MASK, ULONG, ULONG, HANDLE *);
    using NtQueryInformationThreadFn = LONG(NTAPI *)(HANDLE, int, void *, ULONG, ULONG *);
    NtGetNextThreadFn g_nextThread = nullptr;
    NtQueryInformationThreadFn g_queryThread = nullptr;

    void threadName(HANDLE thread, char *out, size_t size)
    {
        out[0] = 0;
        alignas(16) static unsigned char buffer[1024];
        ULONG got = 0;
        constexpr int kThreadNameInformation = 38;
        if (!g_queryThread || g_queryThread(thread, kThreadNameInformation, buffer, sizeof(buffer) - 2, &got) < 0)
            return;
        struct Text
        {
            USHORT length, capacity;
            wchar_t *text;
        };
        const Text *t = reinterpret_cast<const Text *>(buffer);
        const int n = WideCharToMultiByte(CP_UTF8, 0, t->text, t->length / 2, out, static_cast<int>(size) - 1, nullptr, nullptr);
        out[n > 0 ? n : 0] = 0;
    }

    void otherThreads(DWORD crashed, uint32_t depth)
    {
        if (!g_nextThread)
            return;
        HANDLE thread = nullptr;
        int hidden = 0, shown = 0;
        for (int i = 0; i < 512; ++i)
        {
            HANDLE next = nullptr;
            const LONG status = g_nextThread(GetCurrentProcess(), thread, THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, 0, 0, &next);
            if (thread)
                CloseHandle(thread);
            thread = nullptr;
            if (status < 0)
                break;
            thread = next;
            const DWORD id = GetThreadId(thread);
            if (id == GetCurrentThreadId() || id == crashed || id == g_monitorThread || id == g_tee[0].threadId || id == g_tee[1].threadId)
                continue;
            static CONTEXT c;
            c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (SuspendThread(thread) == static_cast<DWORD>(-1))
                continue;
            size_t copied = 0;
            const bool ok = GetThreadContext(thread, &c) != 0;
            if (ok)
                copied = copyStack(c.Rsp, kStackCopy);
            ResumeThread(thread);
            if (!ok || !copied)
                continue;
            unwind(c, copied, c.Rsp, false);
            bool ours = false;
            for (uint32_t f = 0; f < g_chain.count && f < kFirst; ++f)
                if (const Module *m = moduleOf(g_chain.first[f] - (f ? 1u : 0u)))
                    ours |= m->ours;
            if (!ours || shown >= 80)
            {
                ++hidden;
                continue;
            }
            ++shown;
            static char name[128];
            threadName(thread, name, sizeof(name));
            FILETIME made, ended, kernel, user;
            unsigned long long ms = 0;
            if (GetThreadTimes(thread, &made, &ended, &kernel, &user))
                ms = ((static_cast<unsigned long long>(kernel.dwHighDateTime + user.dwHighDateTime) << 32) + kernel.dwLowDateTime + user.dwLowDateTime) / 10000u;
            print("Thread %lu%s%s%s, %.1f s of CPU time%s\n", id, name[0] ? " \"" : "", name, name[0] ? "\"" : "", ms / 1000.0,
                  id == g_windowThread ? ", owns the window" : "");
            printChain(depth, "  ");
        }
        if (thread)
            CloseHandle(thread);
        print("%d other threads belong to Windows and drivers and are not shown.\n", hidden);
    }

    // -----------------------------------------------------------------------------------------
    // C++ exceptions
    // -----------------------------------------------------------------------------------------
    constexpr DWORD kCppException = 0xE06D7363u;
    // The layout the compiler writes (ehdata.h), 64-bit.
    void cppException(const ULONG_PTR *info, ULONG count, const char *&type, char *message, size_t size)
    {
        type = nullptr;
        message[0] = 0;
        if (count < 4 || !info[2] || !info[3])
            return;
        const uintptr_t base = info[3];
        int32_t throwInfo[4] = {}, arrayCount = 0;
        if (!safeRead(reinterpret_cast<void *>(info[2]), throwInfo, sizeof(throwInfo)) ||
            !safeRead(reinterpret_cast<void *>(base + throwInfo[3]), &arrayCount, 4))
            return;
        for (int i = 0; i < arrayCount && i < 16; ++i)
        {
            int32_t at = 0, catchable[7] = {};
            if (!safeRead(reinterpret_cast<void *>(base + throwInfo[3] + 4 + i * 4), &at, 4) ||
                !safeRead(reinterpret_cast<void *>(base + at), catchable, sizeof(catchable)))
                return;
            const char *name = reinterpret_cast<const char *>(base + catchable[1] + 16); // static data of the program
            if (i == 0)
                type = name;
            char text[32];
            safeString(name, text, sizeof(text));
            const char *what = nullptr;
            if (!std::strcmp(text, ".?AVexception@std@@") && safeRead(reinterpret_cast<void *>(info[1] + catchable[2] + 8), &what, sizeof(what)))
                safeString(what, message, size);
        }
    }
    void readableType(const char *decorated, char *out, size_t size) // ".?AVruntime_error@std@@" -> "std::runtime_error"
    {
        char t[200] = "";
        if (decorated)
            safeString(decorated, t, sizeof(t));
        const char *names = t + 4;
        const char *at = std::strchr(t, '@');
        if (std::strncmp(t, ".?A", 3) || !at || std::strchr(names, '$'))
        {
            std::snprintf(out, size, "%s", t[0] ? t : "unknown");
            return;
        }
        const char *end = std::strstr(at, "@@");
        if (at == end || !end)
            std::snprintf(out, size, "%.*s", static_cast<int>(at - names), names);
        else
            std::snprintf(out, size, "%.*s::%.*s", static_cast<int>(end - at - 1), at + 1, static_cast<int>(at - names), names);
    }
    const Thrown *lastThrown(DWORD thread)
    {
        const Thrown *best = nullptr;
        for (const Thrown &t : g_thrown)
            if (t.order.load() && t.thread == thread && (!best || t.order.load() > best->order.load()))
                best = &t;
        return best;
    }

    // -----------------------------------------------------------------------------------------
    // The report
    // -----------------------------------------------------------------------------------------
    const char *codeText(DWORD code)
    {
        switch (code)
        {
        case EXCEPTION_ACCESS_VIOLATION: return "access violation";
        case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction (this processor may lack one the game needs)";
        case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer division by zero";
        case EXCEPTION_INT_OVERFLOW: return "integer overflow";
        case EXCEPTION_IN_PAGE_ERROR: return "a file or the page file could not be read";
        case EXCEPTION_DATATYPE_MISALIGNMENT: return "misaligned data";
        case EXCEPTION_BREAKPOINT: return "breakpoint";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "array bounds exceeded";
        case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "floating-point division by zero";
        case EXCEPTION_FLT_INVALID_OPERATION: return "invalid floating-point operation";
        case 0xC0000374u: return "heap corruption";
        case 0xC0000017u: return "out of memory";
        case kCppException: return "C++ exception";
        default: return "exception";
        }
    }
    const char *kindText(Kind k)
    {
        switch (k)
        {
        case Kind::Hang: return "hang";
        case Kind::GpuLost: return "graphics device lost";
        default: return "crash";
        }
    }
    void whatHappened(const Request &r, char *out, size_t size)
    {
        const DWORD code = r.record.ExceptionCode;
        char type[128] = "", message[200] = "";
        const char *decorated = nullptr;
        if (code == kCppException)
        {
            cppException(r.record.ExceptionInformation, r.record.NumberParameters, decorated, message, sizeof(message));
            readableType(decorated, type, sizeof(type));
            if (!std::strcmp(type, "std::bad_alloc") || !std::strcmp(type, "std::bad_array_new_length"))
                std::snprintf(out, size, "out of memory (%s)", type);
            else
                std::snprintf(out, size, "C++ exception %s%s%s", type, message[0] ? ": " : "", message);
            return;
        }
        switch (r.kind)
        {
        case Kind::Crash:
            if (code == EXCEPTION_ACCESS_VIOLATION && r.record.NumberParameters >= 2)
            {
                const ULONG_PTR how = r.record.ExceptionInformation[0];
                std::snprintf(out, size, "access violation %s 0x%llX (0x%08lX)", how == 0 ? "reading" : how == 1 ? "writing" : "executing",
                              static_cast<unsigned long long>(r.record.ExceptionInformation[1]), code);
            }
            else
                std::snprintf(out, size, "%s (0x%08lX)", codeText(code), code);
            break;
        case Kind::Abort: std::snprintf(out, size, "abort() was called"); break;
        case Kind::PureCall: std::snprintf(out, size, "a pure virtual function was called"); break;
        default: std::snprintf(out, size, "%s", r.text); break;
        }
    }

    void localTime(SYSTEMTIME &t, char *offset, size_t size)
    {
        SYSTEMTIME utc;
        GetSystemTime(&utc);
        GetLocalTime(&t);
        FILETIME a, b;
        SystemTimeToFileTime(&t, &a);
        SystemTimeToFileTime(&utc, &b);
        const long long diff = (static_cast<long long>(a.dwHighDateTime) << 32 | a.dwLowDateTime) - (static_cast<long long>(b.dwHighDateTime) << 32 | b.dwLowDateTime);
        const long long half = 300'000'000LL;
        const int minutes = static_cast<int>((diff + (diff < 0 ? -half : half)) / 600'000'000LL);
        std::snprintf(offset, size, "UTC%c%02d:%02d", minutes < 0 ? '-' : '+', std::abs(minutes) / 60, std::abs(minutes) % 60);
    }

    using NtCreateFileFn = LONG(NTAPI *)(HANDLE *, ACCESS_MASK, void *, void *, LARGE_INTEGER *, ULONG, ULONG, ULONG, ULONG, void *, ULONG);
    NtCreateFileFn g_ntCreateFile = nullptr;
    // CreateFileW and CreateDirectoryW convert the path with memory from the heap, which may be locked or broken.
    // `path` is a full path with single '\\'. INVALID_HANDLE_VALUE: failed, `exists` says whether because it is there.
    enum class Open
    {
        Read,
        NewFile,
        NewFolder,
    };
    HANDLE openFile(const wchar_t *path, Open how, bool *exists = nullptr)
    {
        struct Text
        {
            USHORT length, capacity;
            const wchar_t *text;
        };
        struct Attributes
        {
            ULONG length;
            HANDLE root;
            const Text *name;
            ULONG flags;
            void *security, *quality;
        };
        struct Status
        {
            void *status;
            ULONG_PTR info;
        } io{};
        static wchar_t full[1500];
        const bool network = path[0] == L'\\' && path[1] == L'\\';
        const int n = std::swprintf(full, 1500, network ? L"\\??\\UNC%ls" : L"\\??\\%ls", network ? path + 1 : path);
        HANDLE h = nullptr;
        if (exists)
            *exists = false;
        if (n <= 0 || !g_ntCreateFile)
            return INVALID_HANDLE_VALUE;
        const Text name{static_cast<USHORT>(n * 2), static_cast<USHORT>(n * 2), full};
        const Attributes attributes{sizeof(Attributes), nullptr, &name, 0x40u /*OBJ_CASE_INSENSITIVE*/, nullptr, nullptr};
        const ACCESS_MASK access = how == Open::Read ? GENERIC_READ | SYNCHRONIZE : how == Open::NewFile ? GENERIC_READ | GENERIC_WRITE | DELETE | SYNCHRONIZE : FILE_LIST_DIRECTORY | SYNCHRONIZE;
        constexpr ULONG kOpen = 1, kCreate = 2, kOverwriteIf = 5, kDirectory = 1, kSynchronous = 0x20, kNotDirectory = 0x40;
        const LONG status = g_ntCreateFile(&h, access, const_cast<Attributes *>(&attributes), &io, nullptr, FILE_ATTRIBUTE_NORMAL,
                                           how == Open::NewFile ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                           how == Open::Read ? kOpen : how == Open::NewFile ? kOverwriteIf : kCreate,
                                           kSynchronous | (how == Open::NewFolder ? kDirectory : kNotDirectory), nullptr, 0);
        if (exists)
            *exists = status == static_cast<LONG>(0xC0000035); // STATUS_OBJECT_NAME_COLLISION
        return status >= 0 ? h : INVALID_HANDLE_VALUE;
    }
    bool newFolder(const wchar_t *path, bool *exists = nullptr)
    {
        const HANDLE h = openFile(path, Open::NewFolder, exists);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        CloseHandle(h);
        return true;
    }

    bool reportName(const wchar_t *n) // 2026-12-22_14-03-55 or ..._2
    {
        for (int i = 0; i < 19; ++i)
        {
            const bool dash = i == 4 || i == 7 || i == 13 || i == 16;
            if (dash ? n[i] != L'-' : i == 10 ? n[i] != L'_' : (n[i] < L'0' || n[i] > L'9'))
                return false;
        }
        return !n[19] || (n[19] == L'_' && n[20] >= L'0' && n[20] <= L'9' && !n[21]);
    }
    void deleteReport(const wchar_t *dir, const wchar_t *name)
    {
        static wchar_t path[1400];
        for (const wchar_t *f : {L"report.txt", L"crash.dmp", L"seen"}) // only what these programs write; anything else keeps the folder
        {
            std::swprintf(path, 1400, L"%ls\\%ls\\%ls", dir, name, f);
            DeleteFileW(path);
        }
        std::swprintf(path, 1400, L"%ls\\%ls", dir, name);
        RemoveDirectoryW(path);
    }
    void keepNewest(const wchar_t *dir, int keep)
    {
        wchar_t handled[32] = L""; // a folder that also holds something else stays; go on with the next one
        for (int round = 0; round < 64; ++round)
        {
            static wchar_t pattern[1400];
            static WIN32_FIND_DATAW f;
            std::swprintf(pattern, 1400, L"%ls\\*", dir);
            HANDLE h = FindFirstFileW(pattern, &f);
            if (h == INVALID_HANDLE_VALUE)
                return;
            int count = 0;
            wchar_t oldest[32] = L"";
            do
            {
                if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || !reportName(f.cFileName) ||
                    std::wcscmp(f.cFileName, handled) <= 0)
                    continue;
                ++count;
                if (!oldest[0] || std::wcscmp(f.cFileName, oldest) < 0)
                    std::wcscpy(oldest, f.cFileName);
            } while (FindNextFileW(h, &f));
            FindClose(h);
            if (count <= keep)
                return;
            deleteReport(dir, oldest);
            std::wcscpy(handled, oldest);
        }
    }

    bool openReport(const SYSTEMTIME &t)
    {
        for (const wchar_t *dir : {g_dir, g_fallbackDir})
        {
            if (!dir[0])
                continue;
            if (dir == g_fallbackDir) // its parent may not be there either
            {
                static wchar_t parent[1024];
                std::wcscpy(parent, dir);
                if (wchar_t *s = std::wcsrchr(parent, L'\\'))
                    *s = 0;
                newFolder(parent);
            }
            newFolder(dir);
            for (int i = 1; i < 10; ++i)
            {
                int n = std::swprintf(g_reportDir, 1100, L"%ls\\%04d-%02d-%02d_%02d-%02d-%02d", dir, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
                if (i > 1)
                    std::swprintf(g_reportDir + n, 8, L"_%d", i);
                bool exists = false;
                if (!newFolder(g_reportDir, &exists))
                {
                    if (exists)
                        continue;
                    break;
                }
                static wchar_t file[1300];
                std::swprintf(file, 1300, L"%ls\\report.txt", g_reportDir);
                g_file = openFile(file, Open::NewFile);
                if (g_file != INVALID_HANDLE_VALUE)
                    return true;
                break;
            }
        }
        g_reportDir[0] = 0;
        return false;
    }

    void describeProgram()
    {
        if (!g_hasProbe.load() || !g_probe.describe)
            return;
        static char text[4096];
        text[0] = 0;
        __try
        {
            g_probe.describe(g_probe.user, text, sizeof(text));
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            print("(reading the game's state failed)\n");
        }
        text[sizeof(text) - 1] = 0;
        putClean(text);
        const size_t n = std::strlen(text);
        if (n && text[n - 1] != '\n')
            putRaw("\n");
    }
    void factLines(const char *prefix) // those starting with prefix, or all
    {
        static char line[600];
        for (const char *p = g_facts; *p;)
        {
            const char *end = std::strchr(p, '\n');
            const size_t n = end ? static_cast<size_t>(end - p) : std::strlen(p);
            if (!prefix || !std::strncmp(p, prefix, std::strlen(prefix)))
            {
                std::snprintf(line, sizeof(line), "%.*s\n", static_cast<int>(n), p);
                putClean(line);
            }
            p += n + (end ? 1 : 0);
        }
    }
    void settingsFile()
    {
        static char text[16 * 1024], line[600];
        const HANDLE f = openFile(g_settings, Open::Read);
        DWORD n = 0;
        if (f == INVALID_HANDLE_VALUE || !ReadFile(f, text, sizeof(text) - 1, &n, nullptr))
            print("(no settings file: every setting is at its default)\n");
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        text[n] = 0;
        size_t used = 0;
        for (DWORD i = 0; i <= n; ++i)
            if (i == n || text[i] == '\n' || used + 2 >= sizeof(line))
            {
                line[used] = 0;
                if (used)
                    putClean(line), putRaw("\n");
                used = 0;
            }
            else if (text[i] != '\r')
                line[used++] = text[i];
    }
    void lastOutput(int lines)
    {
        // What is still in the pipe comes first, for a moment.
        for (Tee &t : g_tee)
        {
            const uint32_t before = t.marks.load();
            DWORD n = 0;
            if (const HANDLE write = t.write.load(); write && t.threadId != g_request.thread && WriteFile(write, &kMark, 1, &n, nullptr))
                for (int i = 0; i < 25 && t.marks.load() == before; ++i)
                    Sleep(10);
        }
        const uint64_t end = g_ringEnd.load(std::memory_order_acquire);
        const uint64_t oldest = end > kRingSize - 4096u ? end - (kRingSize - 4096u) : 0; // the writer may still go on
        uint64_t from = end;
        while (from > oldest && lines >= 0)
            if (g_ring[--from % kRingSize] == '\n' && from + 1 != end)
                --lines;
        if (lines < 0)
            ++from;
        static char line[2048];
        size_t used = 0;
        for (uint64_t i = from; i <= end; ++i)
        {
            const char c = i < end ? g_ring[i % kRingSize] : '\n';
            if (c != '\n' && used + 1 < sizeof(line))
                line[used++] = c;
            if (c == '\n' || used + 1 >= sizeof(line))
            {
                line[used] = 0;
                if (used)
                    putClean(line), putRaw("\n");
                used = 0;
            }
        }
        if (from == end)
            print("(nothing was printed)\n");
    }

    void logTail(int lines) // of g_otherLog
    {
        static char text[96 * 1024];
        const HANDLE f = openFile(g_otherLog, Open::Read);
        DWORD n = 0;
        LARGE_INTEGER size{}, at{};
        if (f != INVALID_HANDLE_VALUE && GetFileSizeEx(f, &size))
        {
            at.QuadPart = std::max<long long>(0, size.QuadPart - static_cast<long long>(sizeof(text) - 1));
            SetFilePointerEx(f, at, nullptr, FILE_BEGIN);
            ReadFile(f, text, sizeof(text) - 1, &n, nullptr);
        }
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
        text[n] = 0;
        const char *from = text + n;
        while (from > text && lines >= 0)
            if (*--from == '\n' && from + 1 != text + n)
                --lines;
        if (lines < 0)
            ++from;
        static char line[2048];
        while (*from)
        {
            const size_t len = std::strcspn(from, "\r\n");
            std::snprintf(line, sizeof(line), "%.*s", static_cast<int>(std::min(len, sizeof(line) - 1)), from);
            if (line[0])
                putClean(line), putRaw("\n");
            from += len;
            from += std::strspn(from, "\r\n");
        }
        if (!n)
            print("(no log)\n");
    }

    void writeText(const Request &r, const SYSTEMTIME &t, const char *offset)
    {
        for (int i = 0; i < 100 && !g_factsReady.load(); ++i) // a crash right at the start
            Sleep(10);
        static char what[700];
        whatHappened(r, what, sizeof(what));
        const bool other = r.kind == Kind::Other;
        const Module *exe = other ? (g_otherImage ? moduleOf(g_otherImage) : nullptr) : moduleOf(g_exeBase);
        const bool fatal = r.kind != Kind::Hang && r.kind != Kind::GpuLost;
        putRaw("\xEF\xBB\xBFTHE MARK OF KRI, PC PORT - ");
        putRaw(fatal ? "CRASH REPORT\n" : r.kind == Kind::Hang ? "HANG REPORT\n" : "GRAPHICS DEVICE REPORT\n");
        print("Kind: %s\n", kindText(r.kind));
        print(fatal ? "What happened: %s stopped: %s\n" : "What happened: %s: %s\n", other ? "The game" : g_app, what);
        if (r.record.ExceptionAddress)
        {
            putRaw("Where: ");
            printAddress(reinterpret_cast<uintptr_t>(r.record.ExceptionAddress), false);
            putRaw("\n");
        }
        print("Time: %04d-%02d-%02d %02d:%02d:%02d (%s)\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, offset);
        const ULONGLONG up = (GetTickCount64() - g_startTick) / 1000u;
        if (!other)
            print("Running for: %llu:%02llu:%02llu\n", up / 3600u, up / 60u % 60u, up % 60u);
        print("Version: %s\n", other ? g_otherVersion : g_version);
        print("Build: %s %s\n", exe ? exe->name : "?", exe ? exe->id : "?");
        describeProgram();
        factLines("Windows:");
        factLines("Processor:");
        factLines("Memory:");
        factLines("Graphics card:");
        putRaw("---- end of summary ----\n\n"); // the launcher copies what is above
        putRaw("This file is made for sending. It has no Windows user name, computer name or network address in it: they are\n"
               "replaced by %USERPROFILE%, <user>, <computer> and <address>. Nothing is sent by itself.\n"
               "crash.dmp beside it (a small minidump) helps too, but this file is useful alone. The .dmp holds the program's\n"
               "threads, the names of the loaded files and a copy of each thread's stack: the last few values the program worked\n"
               "with, which can include parts of file names. User and computer name are blanked out in it where they are found.\n");

        if (r.hasContext)
        {
            const CONTEXT &c = r.context;
            const HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, r.thread);
            static char name[128];
            name[0] = 0;
            if (h)
            {
                threadName(h, name, sizeof(name));
                CloseHandle(h);
            }
            section("Thread that stopped");
            print("Thread %lu%s%s%s\n", r.thread, name[0] ? " \"" : "", name, name[0] ? "\"" : "");
            const size_t copied = copyStack(c.Rsp, kStackCopy);
            unwind(c, copied, c.Rsp, true);
            print("%u calls deep\n", g_chain.count);
            printChain(kFirst + kLast, "  ");
            print("rax %016llX  rbx %016llX  rcx %016llX  rdx %016llX\n", c.Rax, c.Rbx, c.Rcx, c.Rdx);
            print("rsi %016llX  rdi %016llX  rbp %016llX  rsp %016llX\n", c.Rsi, c.Rdi, c.Rbp, c.Rsp);
            print("r8  %016llX  r9  %016llX  r10 %016llX  r11 %016llX\n", c.R8, c.R9, c.R10, c.R11);
            print("r12 %016llX  r13 %016llX  r14 %016llX  r15 %016llX\n", c.R12, c.R13, c.R14, c.R15);
            if (const Thrown *e = lastThrown(r.thread))
            {
                static char type[128];
                readableType(e->type, type, sizeof(type));
                section("Last C++ exception thrown on this thread");
                print("%s%s%s\n", type, e->message[0] ? ": " : "", e->message);
                for (int i = 0; i < e->count; ++i)
                {
                    print("  #%-3d ", i);
                    printAddress(reinterpret_cast<uintptr_t>(e->frames[i]), true);
                    putRaw("\n");
                }
            }
        }
        if (other)
        {
            section("Threads");
            putRaw("The program ended before it could write a report itself, so the launcher wrote this one: no call chains.\n");
        }
        else
        {
            section("Other threads");
            otherThreads(r.hasContext ? r.thread : 0, r.kind == Kind::Hang ? 40u : 14u);
        }

        section("System");
        factLines(nullptr);
        MEMORYSTATUSEX ms{sizeof(ms)};
        if (GlobalMemoryStatusEx(&ms))
            print("Memory now: %.1f GB free, page file %.1f GB of %.1f GB free\n", ms.ullAvailPhys / 1073741824.0, ms.ullAvailPageFile / 1073741824.0,
                  ms.ullTotalPageFile / 1073741824.0);
        PROCESS_MEMORY_COUNTERS pm{sizeof(pm)};
        if (!other && K32GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof(pm)))
            print("Memory used by the program: %.0f MB, at most %.0f MB\n", pm.PagefileUsage / 1048576.0, pm.PeakPagefileUsage / 1048576.0);

        section("Settings");
        settingsFile();

        if (!other)
            section("Loaded files");
        static HMODULE loaded[512];
        DWORD bytes = 0;
        if (!other && K32EnumProcessModules(GetCurrentProcess(), loaded, sizeof(loaded), &bytes))
            for (DWORD i = 0; i < std::min<DWORD>(bytes, sizeof(loaded)) / sizeof(HMODULE); ++i)
                moduleOf(reinterpret_cast<uintptr_t>(loaded[i]));
        // One line per file; symbolize.py reads these.
        for (int i = 0; i < g_moduleCount; ++i)
        {
            const Module &m = g_modules[i];
            print("%c %s  base 0x%llX  size 0x%X  id %s\n", m.used ? '*' : ' ', m.name, static_cast<unsigned long long>(m.base), m.size, m.id);
        }

        section("Last output of the program");
        if (other)
            logTail(400);
        else
            lastOutput(400);
        putRaw("\n== End of report ==\n");
        flushFile();
    }

    // -----------------------------------------------------------------------------------------
    // Minidump
    // -----------------------------------------------------------------------------------------
    struct DumpState
    {
        struct Range
        {
            ULONG64 from;
            ULONG size;
        } ranges[16];
        int count = 0, given = 0;
    };
    BOOL CALLBACK dumpCallback(void *param, MINIDUMP_CALLBACK_INPUT *in, MINIDUMP_CALLBACK_OUTPUT *out)
    {
        DumpState &s = *static_cast<DumpState *>(param);
        switch (in->CallbackType)
        {
        case ThreadCallback:
        case ThreadExCallback:
        {
            // A stack that overflowed is 64 MB: its two ends say it all.
            constexpr ULONG64 kTop = 384u * 1024u, kBottom = 64u * 1024u;
            const ULONG64 sp = in->Thread.Context.Rsp, base = std::max(in->Thread.StackBase, in->Thread.StackEnd);
            if (base > sp && base - sp > kTop + kBottom && s.count < 16)
                s.ranges[s.count++] = {sp + kTop, static_cast<ULONG>(base - kBottom - sp - kTop)};
            return TRUE;
        }
        case RemoveMemoryCallback:
            if (s.given >= s.count)
                return FALSE;
            out->MemoryBase = s.ranges[s.given].from;
            out->MemorySize = s.ranges[s.given++].size;
            return TRUE;
        case MemoryCallback:
        case CancelCallback:
            return FALSE;
        default:
            return TRUE;
        }
    }
    void blank(uint8_t *data, size_t size, const void *word, size_t bytes, size_t charBytes)
    {
        const auto *w = static_cast<const uint8_t *>(word);
        const auto same = [&](uint8_t a, uint8_t b) { return lower(static_cast<char>(a)) == lower(static_cast<char>(b)); };
        for (size_t i = 0; i + bytes <= size; ++i)
        {
            if (!same(data[i], w[0]))
                continue;
            size_t k = 1;
            while (k < bytes && same(data[i + k], w[k]))
                ++k;
            if (k == bytes)
                for (size_t c = 0; c < bytes; c += charBytes)
                    data[i + c] = '*';
        }
    }
    bool writeDump(const Request &r)
    {
        static wchar_t path[1300];
        std::swprintf(path, 1300, L"%ls\\crash.dmp", g_reportDir);
        const HANDLE f = openFile(path, Open::NewFile);
        if (f == INVALID_HANDLE_VALUE)
            return false;
        // Windows deletes it if the program ends now: an unfinished dump is useless and the names are still in it.
        FILE_DISPOSITION_INFO unfinished{TRUE};
        SetFileInformationByHandle(f, FileDispositionInfo, &unfinished, sizeof(unfinished));
        static EXCEPTION_RECORD record;
        static CONTEXT context;
        record = r.record;
        context = r.context;
        EXCEPTION_POINTERS pointers{&record, &context};
        MINIDUMP_EXCEPTION_INFORMATION info{r.thread, &pointers, FALSE};
        static DumpState state;
        state = DumpState{};
        MINIDUMP_CALLBACK_INFORMATION callback{&dumpCallback, &state};
        const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpNormal | MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpFilterModulePaths);
        bool ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, type, r.hasContext ? &info : nullptr, nullptr, &callback) != 0;
        LARGE_INTEGER size{};
        if (ok && GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < 64ll << 20)
        {
            ok = false; // unless the names could be blanked out
            if (const HANDLE map = CreateFileMappingW(f, nullptr, PAGE_READWRITE, 0, 0, nullptr))
            {
                if (auto *data = static_cast<uint8_t *>(MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, 0)))
                {
                    const size_t n = static_cast<size_t>(size.QuadPart);
                    for (const wchar_t *w : {g_userW, g_computerW})
                        if (std::wcslen(w) >= 3)
                            blank(data, n, w, std::wcslen(w) * 2u, 2u);
                    for (const char *w : {g_user, g_computer})
                        if (std::strlen(w) >= 4) // shorter ones would hit numbers by chance
                            blank(data, n, w, std::strlen(w), 1u);
                    UnmapViewOfFile(data);
                    ok = true;
                }
                CloseHandle(map);
            }
        }
        else
            ok = false;
        if (ok)
        {
            unfinished.DeleteFile = FALSE;
            ok = SetFileInformationByHandle(f, FileDispositionInfo, &unfinished, sizeof(unfinished)) != 0;
        }
        CloseHandle(f);
        return ok;
    }

    // -----------------------------------------------------------------------------------------
    // Names, on a developer's PC: only when the .pdb is beside the program
    // -----------------------------------------------------------------------------------------
    void writeNames(const Request &r)
    {
        const Module *exe = moduleOf(g_exeBase);
        static wchar_t path[1200], pdb[1200], name[100];
        if (!exe || !exe->pdb[0] || !r.hasContext || !GetModuleFileNameW(nullptr, path, 1100))
            return;
        if (wchar_t *s = std::wcsrchr(path, L'\\'))
            *s = 0;
        widen(exe->pdb, name, 100);
        std::swprintf(pdb, 1200, L"%ls\\%ls", path, name);
        if (GetFileAttributesW(pdb) == INVALID_FILE_ATTRIBUTES)
            return;
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitializeW(GetCurrentProcess(), path, TRUE); // fails when the host profiler did it already: fine
        const size_t copied = copyStack(r.context.Rsp, kStackCopy);
        unwind(r.context, copied, r.context.Rsp, true);
        section("Names (the .pdb was beside the program)");
        for (uint32_t i = 0; i < g_chain.count && i < kFirst; ++i)
        {
            alignas(SYMBOL_INFO) static char buffer[sizeof(SYMBOL_INFO) + 512];
            auto *symbol = reinterpret_cast<SYMBOL_INFO *>(buffer);
            std::memset(buffer, 0, sizeof(buffer));
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 511;
            DWORD64 off = 0;
            const bool ok = SymFromAddr(GetCurrentProcess(), g_chain.first[i] - (i ? 1u : 0u), &off, symbol) != 0;
            print("  #%-3u %s\n", i, ok ? symbol->Name : "?");
        }
        flushFile();
    }

    void toLog(const char *line)
    {
        DWORD n = 0;
        const Tee &t = g_tee[1].out ? g_tee[1] : g_tee[0];
        HANDLE h = t.out ? t.out : GetStdHandle(STD_ERROR_HANDLE);
        if (h && h != INVALID_HANDLE_VALUE)
            WriteFile(h, line, static_cast<DWORD>(std::strlen(line)), &n, nullptr);
    }

    void writeReport(const Request &r)
    {
        SYSTEMTIME t;
        char offset[16];
        localTime(t, offset, sizeof(offset));
        g_moduleCount = 0;
        if (!openReport(t))
        {
            toLog("[crash] the report could not be written\n");
            return;
        }
        writeText(r, t, offset);
        g_textDone.store(true);
        static char path[1300], line[1400], what[700];
        narrow(g_reportDir, path, sizeof(path));
        whatHappened(r, what, sizeof(what));
        std::snprintf(line, sizeof(line), "\n[crash] %s: %s\n[crash] report: %s\n", kindText(r.kind), what, path);
        toLog(line);
        if (r.kind != Kind::Other)
        {
            writeDump(r);
            writeNames(r);
        }
        CloseHandle(g_file);
        g_file = INVALID_HANDLE_VALUE;
        if (wchar_t *s = std::wcsrchr(g_reportDir, L'\\'))
            *s = 0;
        keepNewest(g_reportDir, 10);
    }

    DWORD WINAPI reporterMain(void *)
    {
        char warm[32]; // this thread's part of the C library comes from the heap: now, not in a crash
        std::snprintf(warm, sizeof(warm), "%d %.1f", 1, 0.5);
        wchar_t warmWide[32];
        std::swprintf(warmWide, 32, L"%ls", L"x");
        while (WaitForSingleObject(g_go, INFINITE) == WAIT_OBJECT_0)
        {
            __try
            {
                writeReport(g_request);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                flushFile();
            }
            SetEvent(g_done);
        }
        return 0;
    }

    // Hands a report to the reporter thread and waits. False: not made (another one is being made, or one was made
    // for this crash already).
    bool raise(Kind kind, const EXCEPTION_RECORD *record, const CONTEXT *context, const char *text, bool fatal)
    {
        const DWORD me = GetCurrentThreadId();
        if (!g_installed.load() || me == g_reporterThread || g_owner.load() == me)
            return false;
        DWORD none = 0;
        for (int i = 0; !g_owner.compare_exchange_strong(none, me); ++i, none = 0)
        {
            // Another thread crashed first: let its report finish, this thread may be about to end the process.
            if (!fatal || i > 400 || g_fatalDone.load())
                return false;
            Sleep(50);
        }
        g_textDone.store(false);
        g_request.kind = kind;
        g_request.record = record ? *record : EXCEPTION_RECORD{};
        g_request.hasContext = context != nullptr;
        if (context)
            g_request.context = *context;
        g_request.thread = me;
        std::snprintf(g_request.text, sizeof(g_request.text), "%s", text ? text : "");
        SetEvent(g_go);
        bool finished = WaitForSingleObject(g_done, 8000) == WAIT_OBJECT_0;
        if (!finished && !g_textDone.load())
            finished = WaitForSingleObject(g_done, 12000) == WAIT_OBJECT_0;
        if (fatal)
            g_fatalDone.store(true); // and stays the owner: one report per crash
        else if (finished)
            g_owner.store(0);
        return finished;
    }

    // -----------------------------------------------------------------------------------------
    // What ends a program
    // -----------------------------------------------------------------------------------------
    LONG WINAPI onUnhandled(EXCEPTION_POINTERS *e)
    {
        const DWORD code = e->ExceptionRecord->ExceptionCode;
        const bool first = !g_fatalDone.load();
        const bool finished = raise(Kind::Crash, e->ExceptionRecord, e->ContextRecord, nullptr, true);
        // With a broken or locked heap Windows' own clean-up could wait forever and leave a dead window behind.
        if (code == 0xC0000374u || (first && !finished))
            TerminateProcess(GetCurrentProcess(), code);
        return EXCEPTION_CONTINUE_SEARCH; // Windows ends the program as usual
    }
    __declspec(noinline) void noteThrow(const EXCEPTION_RECORD &r)
    {
        const uint32_t n = g_throwCount.fetch_add(1u, std::memory_order_relaxed);
        Thrown &t = g_thrown[n % 8u];
        t.order.store(0);
        t.thread = GetCurrentThreadId();
        cppException(r.ExceptionInformation, r.NumberParameters, t.type, t.message, sizeof(t.message));
        t.count = RtlCaptureStackBackTrace(2, 32, t.frames, nullptr);
        t.order.store(n + 1u);
    }
    LONG WINAPI onFirstChance(EXCEPTION_POINTERS *e)
    {
        const DWORD code = e->ExceptionRecord->ExceptionCode;
        // Before anything else sees a stack overflow: the unhandled filter needs more stack than there is.
        // Heap corruption ends the program without asking the filter.
        if (code == EXCEPTION_STACK_OVERFLOW || code == 0xC0000374u)
            return onUnhandled(e);
        if (code == kCppException)
            noteThrow(*e->ExceptionRecord);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    __declspec(noinline) void raiseHere(Kind kind, DWORD code, const char *text)
    {
        CONTEXT c{};
        RtlCaptureContext(&c);
        EXCEPTION_RECORD r{};
        r.ExceptionCode = code;
        r.ExceptionAddress = _ReturnAddress();
        raise(kind, &r, &c, text, true);
    }
    void onAbort(int)
    {
        // abort() from terminate(): the exception it is about.
        if (void **current = __current_exception(); current && *current)
        {
            EXCEPTION_RECORD r{};
            if (safeRead(*current, &r, sizeof(r)) && r.ExceptionCode == kCppException)
            {
                CONTEXT c{};
                RtlCaptureContext(&c);
                r.ExceptionAddress = nullptr;
                raise(Kind::Abort, &r, &c, nullptr, true);
                return;
            }
        }
        raiseHere(Kind::Abort, 0x40000015u, nullptr);
    }
    void onPureCall()
    {
        raiseHere(Kind::PureCall, 0xC0000025u, nullptr);
        TerminateProcess(GetCurrentProcess(), 0xC0000025u);
    }
    void onInvalidParameter(const wchar_t *expression, const wchar_t *function, const wchar_t *, unsigned, uintptr_t)
    {
        char text[256] = "a C library function was given an invalid parameter", name[100] = "", what[100] = "";
        if (function) // only debug builds of the library say which
        {
            narrow(function, name, sizeof(name));
            narrow(expression ? expression : L"", what, sizeof(what));
            std::snprintf(text, sizeof(text), "%s was given an invalid parameter (%s)", name, what);
        }
        raiseHere(Kind::InvalidParameter, 0xC0000417u, text);
        TerminateProcess(GetCurrentProcess(), 0xC0000417u);
    }

    // -----------------------------------------------------------------------------------------
    // System facts: once, at start-up, on the monitor thread
    // -----------------------------------------------------------------------------------------
    size_t g_factsUsed = 0;
    void fact(const char *format, ...)
    {
        if (g_factsUsed + 2 >= sizeof(g_facts))
            return;
        va_list args;
        va_start(args, format);
        const int n = std::vsnprintf(g_facts + g_factsUsed, sizeof(g_facts) - g_factsUsed, format, args);
        va_end(args);
        if (n > 0)
            g_factsUsed = std::min(g_factsUsed + static_cast<size_t>(n), sizeof(g_facts) - 1);
    }
    void factWindows()
    {
        using GetVersionFn = LONG(WINAPI *)(OSVERSIONINFOW *);
        OSVERSIONINFOW v{sizeof(v)};
        if (const auto get = reinterpret_cast<GetVersionFn>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"))))
            get(&v);
        const auto text = [](const wchar_t *name, char *out, size_t size) {
            wchar_t w[128] = L"";
            DWORD n = sizeof(w);
            RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", name, RRF_RT_REG_SZ, nullptr, w, &n);
            narrow(w, out, size);
        };
        char display[64], edition[64];
        text(L"DisplayVersion", display, sizeof(display));
        text(L"EditionID", edition, sizeof(edition));
        DWORD patch = 0, n = sizeof(patch);
        RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR", RRF_RT_REG_DWORD, nullptr, &patch, &n);
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        fact("Windows: %s %s %s, build %lu.%lu%s\n", v.dwBuildNumber >= 22000 ? "11" : "10", edition, display, v.dwBuildNumber, patch,
             GetProcAddress(ntdll, "wine_get_version") ? ", under Wine" : "");
    }
    void factProcessor()
    {
        int r[4] = {};
        char brand[49] = "";
        __cpuid(r, 0x80000000);
        if (static_cast<unsigned>(r[0]) >= 0x80000004u)
            for (int i = 0; i < 3; ++i)
                __cpuid(reinterpret_cast<int *>(brand + i * 16), 0x80000002 + i);
        const char *name = brand;
        while (*name == ' ')
            ++name;
        alignas(8) static unsigned char buffer[64 * 1024];
        DWORD size = sizeof(buffer);
        int cores = 0, threads = 0, perClass[8] = {}, highest = 0;
        if (GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buffer), &size))
            for (DWORD at = 0; at < size;)
            {
                const auto *p = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *>(buffer + at);
                ++cores;
                const int kind = std::min<int>(p->Processor.EfficiencyClass, 7);
                ++perClass[kind];
                highest = std::max(highest, kind);
                for (WORD g = 0; g < p->Processor.GroupCount; ++g)
                    threads += static_cast<int>(__popcnt64(p->Processor.GroupMask[g].Mask));
                at += p->Size;
            }
        char kinds[96] = "";
        if (highest > 0)
            std::snprintf(kinds, sizeof(kinds), " (%d performance, %d efficiency)", perClass[highest], cores - perClass[highest]);
        fact("Processor: %s, %d cores%s, %d threads%s\n", name, cores, kinds, threads,
             IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE) ? "" : ", NO AVX2");
        MEMORYSTATUSEX ms{sizeof(ms)};
        if (GlobalMemoryStatusEx(&ms))
            fact("Memory: %.1f GB\n", ms.ullTotalPhys / 1073741824.0);
    }
    void factGraphics()
    {
        IDXGIFactory1 *factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        {
            fact("Graphics card: unknown (DXGI does not start)\n");
            return;
        }
        IDXGIAdapter1 *adapter = nullptr;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK && i < 8; ++i)
        {
            DXGI_ADAPTER_DESC1 d{};
            adapter->GetDesc1(&d);
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            {
                char name[256] = "";
                narrow(d.Description, name, sizeof(name));
                LARGE_INTEGER v{};
                adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v);
                const DWORD hi = static_cast<DWORD>(v.HighPart), lo = v.LowPart;
                fact("Graphics card: %s, driver %u.%u.%u.%u, %.1f GB (vendor %04X, device %04X)\n", name, HIWORD(hi), LOWORD(hi), HIWORD(lo), LOWORD(lo),
                     d.DedicatedVideoMemory / 1073741824.0, d.VendorId, d.DeviceId);
                IDXGIOutput *output = nullptr;
                for (UINT o = 0; adapter->EnumOutputs(o, &output) == S_OK && o < 8; ++o)
                {
                    DXGI_OUTPUT_DESC od{};
                    output->GetDesc(&od);
                    DEVMODEW mode{};
                    mode.dmSize = sizeof(mode);
                    EnumDisplaySettingsW(od.DeviceName, ENUM_CURRENT_SETTINGS, &mode);
                    const char *hdr = "HDR unknown";
                    IDXGIOutput6 *six = nullptr;
                    if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&six))))
                    {
                        DXGI_OUTPUT_DESC1 o1{};
                        if (SUCCEEDED(six->GetDesc1(&o1)))
                            hdr = o1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ? "HDR on" : "HDR off";
                        six->Release();
                    }
                    fact("Display: %lux%lu at %lu Hz, %s%s\n", mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency, hdr,
                         od.DesktopCoordinates.left == 0 && od.DesktopCoordinates.top == 0 ? ", main" : "");
                    output->Release();
                }
            }
            adapter->Release();
        }
        factory->Release();
    }

    // -----------------------------------------------------------------------------------------
    // Hangs, lost graphics devices
    // -----------------------------------------------------------------------------------------
    BOOL CALLBACK findMinimized(HWND h, LPARAM found)
    {
        if (IsIconic(h) && IsWindowVisible(h))
            *reinterpret_cast<bool *>(found) = true;
        return TRUE;
    }
    // The window thread is allowed to stand still: the window is minimized, being dragged, has its menu or a message
    // box open, or the PC is locked.
    bool windowMayWait()
    {
        GUITHREADINFO g{sizeof(g)};
        if (GetGUIThreadInfo(g_windowThread, &g))
        {
            if (g.flags & (GUI_INMOVESIZE | GUI_INMENUMODE | GUI_SYSTEMMENUMODE | GUI_POPUPMENUMODE))
                return true;
            wchar_t name[16] = L"";
            if (g.hwndActive && GetClassNameW(g.hwndActive, name, 16) && !std::wcscmp(name, L"#32770"))
                return true;
        }
        bool minimized = false;
        EnumThreadWindows(g_windowThread, &findMinimized, reinterpret_cast<LPARAM>(&minimized));
        if (minimized)
            return true;
        const HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
        if (!desk)
            return true;
        CloseDesktop(desk);
        return false;
    }

    bool g_forceHang = false; // MOK_CRASH_TEST=hang: the signs of life are ignored

    void monitorTick()
    {
        // A graphics device that is gone.
        if (ID3D11Device *d = g_d3d11.load())
        {
            const HRESULT why = d->GetDeviceRemovedReason();
            if (why != S_OK)
            {
                char text[128];
                std::snprintf(text, sizeof(text), "the Direct3D 11 device was removed (0x%08lX)", static_cast<unsigned long>(why));
                gpuLost(text);
            }
        }
        if (g_gpuLostPending.load() && !g_gpuLostDone.exchange(true))
            raise(Kind::GpuLost, nullptr, nullptr, g_gpuLostText, false);

        if (!g_watchdog || !g_hasProbe.load())
            return;
        static const double s_limit = [] {
            const char *v = std::getenv("MOK_HANG_SECONDS");
            return v ? std::atof(v) : 10.0;
        }();
        static bool s_reported = false, s_gameStarted = false;
        static uint32_t s_window = 0, s_loading = 0;
        static uint64_t s_game = 0;
        static double s_windowAt = 0, s_gameAt = 0, s_last = 0;
        static ULONGLONG s_lastTick = 0;
        if (s_limit <= 0 || s_reported)
            return;
        ULONGLONG awake = 0;
        QueryUnbiasedInterruptTime(&awake); // stands still while the PC sleeps
        const double now = awake / 1e7;
        const ULONGLONG tick = GetTickCount64();
        const bool gap = s_last == 0 || now - s_last > 3.0 || static_cast<double>(tick - s_lastTick) / 1000.0 > now - s_last + 2.0;
        s_last = now;
        s_lastTick = tick;

        const uint32_t window = g_beats[kWindow].load(std::memory_order_relaxed), loading = g_beats[kLoading].load(std::memory_order_relaxed);
        const uint64_t game = g_probe.gameProgress ? g_probe.gameProgress(g_probe.user) : 0;
        if (gap || g_busy.load() > 0 || IsDebuggerPresent() || (!g_forceHang && window != s_window))
            s_windowAt = now;
        if (gap || g_busy.load() > 0 || IsDebuggerPresent() || (!g_forceHang && (game != s_game || loading != s_loading)))
            s_gameAt = now;
        s_gameStarted |= game != 0;
        s_window = window;
        s_loading = loading;
        s_game = game;
        const bool windowStuck = window != 0 && now - s_windowAt >= s_limit;
        // The game itself gets longer: it may think for a while between two pictures.
        const bool gameStuck = s_gameStarted && now - s_gameAt >= 2.0 * s_limit;
        if (!windowStuck && !gameStuck)
            return;
        if (windowMayWait())
        {
            s_windowAt = s_gameAt = now;
            return;
        }
        s_reported = true;
        char text[256];
        std::snprintf(text, sizeof(text), "no sign of life for %.0f s from %s (last picture of the game %.0f s ago)",
                      now - (windowStuck ? s_windowAt : s_gameAt), windowStuck ? "the window" : "the game, though the window still works", now - s_gameAt);
        raise(Kind::Hang, nullptr, nullptr, text, false);
    }

    // -----------------------------------------------------------------------------------------
    // MOK_CRASH_TEST=<kind>[,<seconds>] (the launcher: MOK_LAUNCHER_CRASH_TEST)
    // -----------------------------------------------------------------------------------------
    struct Base;
    void callPure(Base *b);
    struct Base
    {
        Base() { callPure(this); }
        virtual ~Base() = default;
        virtual void pure() = 0;
    };
    struct Derived : Base
    {
        void pure() override {}
    };
    __declspec(noinline) void callPure(Base *b) { b->pure(); }
#pragma warning(push)
#pragma warning(disable : 4717 4702 4722)
    __declspec(noinline) int recurse(int n)
    {
        volatile char room[2048];
        room[0] = static_cast<char>(n);
        return n < 0 ? 0 : recurse(n + 1) + room[0];
    }
    __declspec(noinline) void throwOut() { throw std::runtime_error("test exception"); }
    void throwInNoexcept() noexcept { throwOut(); }
    void allocateAll() noexcept
    {
        volatile size_t huge = static_cast<size_t>(1) << 62;
        volatile char *p = new char[huge];
        p[0] = 1;
    }
    __declspec(noinline) void crashNow(const char *kind)
    {
        const auto is = [&](const char *k) { return !std::strcmp(kind, k); };
        if (is("access"))
            *reinterpret_cast<volatile int *>(8) = 1;
        else if (is("jump"))
            reinterpret_cast<void (*)()>(static_cast<uintptr_t>(0))();
        else if (is("illegal"))
            __ud2();
        else if (is("stack"))
            recurse(1);
        else if (is("throw"))
            throwInNoexcept();
        else if (is("terminate"))
            std::terminate();
        else if (is("abort"))
            std::abort();
        else if (is("purecall"))
            Derived d;
        else if (is("parameter"))
            _close(-5), std::printf(nullptr);
        else if (is("memory"))
            allocateAll();
        else if (is("heaplock")) // while the heap is locked by the crashed thread
        {
            HeapLock(GetProcessHeap());
            *reinterpret_cast<volatile int *>(8) = 1;
        }
        else if (is("heap"))
        {
            auto *p = static_cast<char *>(HeapAlloc(GetProcessHeap(), 0, 64));
            std::memset(p, 0x41, 256);
            HeapFree(GetProcessHeap(), 0, p);
            HeapFree(GetProcessHeap(), 0, p);
        }
        else if (is("fastfail")) // no handler sees this one; the launcher writes a short report
            __fastfail(7);
        else if (is("caught"))
        {
            try
            {
                throwOut();
            }
            catch (const std::exception &e)
            {
                caughtException("the test", e.what());
            }
            std::_Exit(1);
        }
        else if (is("gpu"))
            gpuLost("test: the graphics device was lost");
        else if (is("hang"))
            g_forceHang = true;
    }
#pragma warning(pop)
    char g_testKind[32] = "";
    DWORD g_testDelay = 0;
    DWORD WINAPI testMain(void *)
    {
        initThread("crash test");
        Sleep(g_testDelay);
        char line[96];
        std::snprintf(line, sizeof(line), "[crash] forced for a test: %s\n", g_testKind);
        toLog(line);
        crashNow(g_testKind);
        return 0;
    }

    DWORD WINAPI monitorMain(void *)
    {
        SetThreadDescription(GetCurrentThread(), L"crash monitor");
        factWindows();
        factProcessor();
        ULARGE_INTEGER room{};
        wchar_t drive[4] = {g_dir[0], L':', L'\\', 0};
        if (g_dir[0] && g_dir[1] == L':' && GetDiskFreeSpaceExW(drive, &room, nullptr, nullptr))
            fact("Free space on the game's drive at the start: %.1f GB\n", room.QuadPart / 1073741824.0);
        factGraphics();
        g_factsReady.store(true);
        if (g_testKind[0])
            if (const HANDLE t = CreateThread(nullptr, 1u << 20, testMain, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr))
                CloseHandle(t);
        for (;;)
        {
            WaitForSingleObject(g_monitorWake, 1000);
            monitorTick();
        }
    }

    // -----------------------------------------------------------------------------------------
    // Output: stdout and stderr go through a pipe to where they went before, and into the ring
    // -----------------------------------------------------------------------------------------
    // Vulkan reports a lost device through its callers' messages, so those are watched instead of every call.
    void watchLine(Tee &t, const char *data, size_t n)
    {
        static const char kWord[] = "ERROR_DEVICE_LOST";
        constexpr size_t kLen = sizeof(kWord) - 1;
        if (g_gpuLostPending.load(std::memory_order_relaxed))
            return;
        for (size_t i = 0; i < n; ++i) // across two reads as well
        {
            if (data[i] != kWord[t.matched])
                t.matched = data[i] == kWord[0] ? 1u : 0u;
            else if (++t.matched == kLen)
            {
                t.matched = 0;
                gpuLost("the Vulkan device was lost (VK_ERROR_DEVICE_LOST); the program's last output says where");
                return;
            }
        }
    }
    DWORD WINAPI teeMain(void *param)
    {
        Tee &t = *static_cast<Tee *>(param);
        SetThreadDescription(GetCurrentThread(), L"crash output");
        DWORD n = 0;
        for (;;)
        {
            if (!ReadFile(t.read, t.buffer, sizeof(t.buffer), &n, nullptr))
                return 0; // flushOutput closed the other end and everything has been read
            const bool mark = std::memchr(t.buffer, kMark, n) != nullptr;
            if (mark)
                n = static_cast<DWORD>(std::remove(t.buffer, t.buffer + n, kMark) - t.buffer);
            ringWrite(t.buffer, n);
            if (mark)
                t.marks.fetch_add(1);
            DWORD done = 0, wrote = 0;
            while (t.out && done < n && WriteFile(t.out, t.buffer + done, n - done, &wrote, nullptr) && wrote)
                done += wrote;
            watchLine(t, t.buffer, n);
        }
    }
    // A file descriptor whose output goes to `out` and into the ring; -1 when it cannot be made.
    int startTee(Tee &t, HANDLE out)
    {
        HANDLE write = nullptr;
        if (!CreatePipe(&t.read, &write, nullptr, 1u << 20))
        {
            t.read = nullptr;
            return -1;
        }
        t.out = out == INVALID_HANDLE_VALUE ? nullptr : out;
        t.thread = CreateThread(nullptr, 256u * 1024u, teeMain, &t, STACK_SIZE_PARAM_IS_A_RESERVATION, &t.threadId);
        if (!t.thread)
            return -1;
        SetThreadPriority(t.thread, THREAD_PRIORITY_ABOVE_NORMAL); // or the pipe could fill up while the game keeps every core busy
        t.write.store(write);
        return _open_osfhandle(reinterpret_cast<intptr_t>(write), _O_TEXT); // text mode, as stdout and stderr have it
    }
    bool sameTarget(HANDLE a, HANDLE b)
    {
        const DWORD type = GetFileType(a);
        if (a == b || type != GetFileType(b))
            return a == b;
        if (type == FILE_TYPE_CHAR)
            return true; // the console
        if (type == FILE_TYPE_DISK)
        {
            BY_HANDLE_FILE_INFORMATION x{}, y{};
            return GetFileInformationByHandle(a, &x) && GetFileInformationByHandle(b, &y) && x.dwVolumeSerialNumber == y.dwVolumeSerialNumber &&
                   x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
        }
        using Compare = BOOL(WINAPI *)(HANDLE, HANDLE);
        const auto compare = reinterpret_cast<Compare>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles")));
        return compare && compare(a, b);
    }
    void captureStreams()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        FILE *f = nullptr;
        if (_fileno(stdout) < 0) // a windowed program started without a console or a log
            freopen_s(&f, "NUL", "w", stdout);
        if (_fileno(stderr) < 0)
            freopen_s(&f, "NUL", "w", stderr);
        const int out = _fileno(stdout), err = _fileno(stderr);
        if (out < 0 || err < 0)
            return;
        g_savedOut = _dup(out);
        g_savedErr = _dup(err);
        if (g_savedOut < 0 || g_savedErr < 0)
            return;
        const HANDLE outHandle = reinterpret_cast<HANDLE>(_get_osfhandle(g_savedOut)), errHandle = reinterpret_cast<HANDLE>(_get_osfhandle(g_savedErr));
        const int first = startTee(g_tee[0], outHandle);
        const int second = first < 0 || sameTarget(outHandle, errHandle) ? first : startTee(g_tee[1], errHandle);
        if (first < 0 || second < 0)
            return; // both streams stay as they were
        _dup2(first, out);
        _dup2(second, err);
        _close(first);
        if (second != first)
            _close(second);
        if (GetFileType(outHandle) == FILE_TYPE_CHAR)
            std::setvbuf(stdout, nullptr, _IONBF, 0); // as a console has it
        std::atexit(&flushOutput);
    }

    void privateNames()
    {
        DWORD n = 256;
        if (!GetUserNameW(g_userW, &n))
            g_userW[0] = 0;
        n = 256;
        if (!GetComputerNameW(g_computerW, &n))
            g_computerW[0] = 0;
        narrow(g_userW, g_user, sizeof(g_user));
        narrow(g_computerW, g_computer, sizeof(g_computer));
        wchar_t home[512] = L"";
        if (GetEnvironmentVariableW(L"USERPROFILE", home, 512) < 512)
            narrow(home, g_home, sizeof(g_home));
    }
    void workingFolder(const wchar_t *name, wchar_t *out, size_t size)
    {
        const DWORD n = GetCurrentDirectoryW(static_cast<DWORD>(size), out);
        if (!n || n + std::wcslen(name) + 2 > size)
            out[0] = 0;
        std::wcscat(out, out[0] && out[std::wcslen(out) - 1] == L'\\' ? L"" : L"\\");
        std::wcscat(out, name);
    }
    void readVersion()
    {
        static wchar_t path[1200];
        if (!GetModuleFileNameW(nullptr, path, 1100))
            return;
        if (wchar_t *s = std::wcsrchr(path, L'\\'))
            std::wcscpy(s + 1, L"version.txt");
        const HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE)
            return;
        DWORD n = 0;
        char text[64] = "";
        ReadFile(f, text, sizeof(text) - 1, &n, nullptr);
        CloseHandle(f);
        const char *t = std::strncmp(text, "\xEF\xBB\xBF", 3) ? text : text + 3;
        if (const size_t len = std::strcspn(t, "\r\n"))
            std::snprintf(g_version, sizeof(g_version), "%.*s", static_cast<int>(len), t);
    }
} // namespace

void install(const Options &o) noexcept
{
    if (g_installed.load())
        return;
    g_startTick = GetTickCount64();
    std::snprintf(g_app, sizeof(g_app), "%s", o.app);
    g_exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (o.version)
        std::snprintf(g_version, sizeof(g_version), "%s", o.version);
    else
        readVersion();
    privateNames();
    workingFolder(L"crash_reports", g_dir, 1000);
    workingFolder(L"pc_settings.ini", g_settings, 1000);
    setDirectory(o.directory, o.settings);
    wchar_t local[900] = L"";
    if (const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 900); n && n < 900)
        std::swprintf(g_fallbackDir, 1024, L"%ls\\MarkOfKri\\crash_reports", local);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    g_nextThread = reinterpret_cast<NtGetNextThreadFn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "NtGetNextThread")));
    g_queryMemory = reinterpret_cast<NtQueryVirtualMemoryFn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "NtQueryVirtualMemory")));
    g_ntCreateFile = reinterpret_cast<NtCreateFileFn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "NtCreateFile")));
    g_queryThread = reinterpret_cast<NtQueryInformationThreadFn>(reinterpret_cast<void *>(GetProcAddress(ntdll, "NtQueryInformationThread")));
    g_stackCopy = static_cast<uint8_t *>(VirtualAlloc(nullptr, kStackCopy, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)); // no memory until used
    g_go = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_monitorWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_watchdog = o.watchdog;
    if (!g_stackCopy || !g_go || !g_done || !g_monitorWake)
        return;
    if (const char *test = std::getenv(o.testVariable))
    {
        const size_t n = std::strcspn(test, ",");
        std::snprintf(g_testKind, sizeof(g_testKind), "%.*s", static_cast<int>(n), test);
        g_testDelay = static_cast<DWORD>((test[n] ? std::atof(test + n + 1) : 0.0) * 1000.0);
    }
    if (o.captureOutput)
        captureStreams();
    const HANDLE reporter = CreateThread(nullptr, 1u << 20, reporterMain, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_reporterThread);
    if (!reporter)
        return;
    SetThreadDescription(reporter, L"crash reporter");
    CloseHandle(reporter);
    g_installed.store(true);
    initThread(nullptr);
    AddVectoredExceptionHandler(1, &onFirstChance);
    SetUnhandledExceptionFilter(&onUnhandled);
    std::signal(SIGABRT, &onAbort);
    _set_purecall_handler(&onPureCall);
    _set_invalid_parameter_handler(&onInvalidParameter);
    if (const HANDLE monitor = CreateThread(nullptr, 512u * 1024u, monitorMain, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_monitorThread))
    {
        SetThreadPriority(monitor, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(monitor);
    }
}

void setDirectory(const char *directory, const char *settings) noexcept
{
    if (directory)
        widen(directory, g_dir, 1000);
    if (settings)
        widen(settings, g_settings, 1000);
    for (wchar_t *p : {g_dir, g_settings})
        for (; *p; ++p)
            if (*p == L'/')
                *p = L'\\';
}

void setProbe(const Probe &probe) noexcept
{
    g_hasProbe.store(false);
    g_probe = probe;
    g_windowThread = GetCurrentThreadId();
    g_hasProbe.store(true);
}

void initThread(const char *name) noexcept
{
    ULONG keep = 64u * 1024u;
    SetThreadStackGuarantee(&keep);
    if (name)
    {
        wchar_t w[64];
        widen(name, w, 64);
        SetThreadDescription(GetCurrentThread(), w);
    }
}

void watchD3D11(void *device) noexcept
{
    auto *d = static_cast<ID3D11Device *>(device);
    if (d)
        d->AddRef();
    g_d3d11.exchange(d); // the one before is not released: the monitor may be asking it right now, and there are few
}

void gpuLost(const char *what) noexcept
{
    if (g_gpuLostPending.load())
        return;
    std::snprintf(g_gpuLostText, sizeof(g_gpuLostText), "%s", what);
    if (!g_gpuLostPending.exchange(true) && g_monitorWake)
        SetEvent(g_monitorWake);
}

void caughtException(const char *where, const char *what) noexcept
{
    char text[400];
    std::snprintf(text, sizeof(text), "%s ended because of an error: %s", where, what);
    raiseHere(Kind::Caught, 0u, text);
}

bool reportOther(const char *what, const char *program, const char *version, const char *logFile) noexcept
{
    widen(logFile, g_otherLog, 1024);
    for (wchar_t *p = g_otherLog; *p; ++p)
        if (*p == L'/')
            *p = L'\\';
    std::snprintf(g_otherVersion, sizeof(g_otherVersion), "%s", version);
    wchar_t path[1024];
    widen(program, path, 1024);
    const HMODULE image = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE); // for its build id; none of it runs
    g_otherImage = reinterpret_cast<uintptr_t>(image) & ~static_cast<uintptr_t>(3);
    const bool ok = raise(Kind::Other, nullptr, nullptr, what, false);
    g_otherImage = 0;
    if (image)
        FreeLibrary(image);
    return ok;
}

void log(const char *line) noexcept
{
    ringWrite(line, std::strlen(line));
    ringWrite("\n", 1);
}

void flushOutput() noexcept
{
    std::fflush(stdout);
    std::fflush(stderr);
    if (!g_tee[0].thread || g_savedOut < 0)
        return;
    for (Tee &t : g_tee)
        t.write.store(nullptr);
    // From here on straight to where it goes. That closes the pipes, and their threads end when they are empty.
    _dup2(g_savedOut, _fileno(stdout));
    _dup2(g_savedErr, _fileno(stderr));
    for (Tee &t : g_tee)
        if (t.thread)
            WaitForSingleObject(t.thread, 1000);
}
} // namespace mokcrash

#else // other systems: the same interface, nothing behind it yet

namespace mokcrash
{
void install(const Options &) noexcept {}
void setDirectory(const char *, const char *) noexcept {}
void setProbe(const Probe &) noexcept {}
void initThread(const char *) noexcept {}
void watchD3D11(void *) noexcept {}
void gpuLost(const char *) noexcept {}
void caughtException(const char *, const char *) noexcept {}
bool reportOther(const char *, const char *, const char *, const char *) noexcept { return false; }
void log(const char *) noexcept {}
void flushOutput() noexcept {}
} // namespace mokcrash

#endif
