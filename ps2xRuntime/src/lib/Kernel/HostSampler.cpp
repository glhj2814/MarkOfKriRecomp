// PS2X_HOST_SAMPLE=1: statistical host profiler for the runtime's busy threads (EE, GS).
//
// A background thread suspends each registered thread about once per millisecond, copies its
// registers and the top of its stack into preallocated buffers (nothing may allocate while a
// target is suspended: it could hold the heap lock), resumes it, then unwinds the copy offline
// with the x64 unwind tables. Every 5 seconds it prints, per thread, the functions with the most
// self samples (top frame) and inclusive samples (anywhere on the stack), resolved through
// dbghelp. Release builds linked with /DEBUG give public symbol names; code in static functions
// is attributed to the nearest preceding public symbol.
#if defined(_WIN32)

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "mok_crash_report.h"

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winmm.lib")

namespace
{
    constexpr size_t kStackCopyBytes = 256u * 1024u;
    constexpr int kMaxFrames = 48;
    constexpr size_t kMaxTargets = 64u;

    bool samplerEnabled()
    {
        static const bool enabled = []() {
            const char *v = std::getenv("PS2X_HOST_SAMPLE");
            return v != nullptr && v[0] != '\0' && v[0] != '0';
        }();
        return enabled;
    }

    struct Target
    {
        HANDLE handle = nullptr;
        std::string name;
        uint32_t samples = 0u;
        std::unordered_map<uint64_t, uint32_t> self;
        std::unordered_map<uint64_t, uint32_t> inclusive;
        std::unordered_map<uint64_t, uint32_t> selfAddress; // PS2X_HOST_SAMPLE=lines
        std::unordered_map<uint64_t, uint32_t> extCaller;   // lines: first exe frame under a leaf outside the exe
    };

    bool samplerLines()
    {
        static const bool lines = []() {
            const char *v = std::getenv("PS2X_HOST_SAMPLE");
            return v != nullptr && std::strcmp(v, "lines") == 0;
        }();
        return lines;
    }

    std::mutex g_targetsMutex;
    Target g_targets[kMaxTargets];
    std::atomic<size_t> g_targetCount{0};
    std::atomic<bool> g_samplerStarted{false};

    struct SymbolInfo
    {
        uint64_t start = 0u;
        std::string name;
    };

    const SymbolInfo &resolve(std::unordered_map<uint64_t, SymbolInfo> &cache, uint64_t address)
    {
        auto it = cache.find(address);
        if (it != cache.end())
            return it->second;

        SymbolInfo info;
        alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 512];
        SYMBOL_INFO *sym = reinterpret_cast<SYMBOL_INFO *>(buffer);
        std::memset(buffer, 0, sizeof(buffer));
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 511;
        DWORD64 displacement = 0;
        if (SymFromAddr(GetCurrentProcess(), address, &displacement, sym))
        {
            info.start = sym->Address;
            info.name = sym->Name;
        }
        else
        {
            char modName[MAX_PATH] = "?";
            HMODULE module = nullptr;
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(address), &module) &&
                module != nullptr)
            {
                char path[MAX_PATH];
                if (GetModuleFileNameA(module, path, MAX_PATH) != 0)
                {
                    const char *base = std::strrchr(path, '\\');
                    std::snprintf(modName, sizeof(modName), "%s", base ? base + 1 : path);
                }
            }
            // Group unknown code by 4KB page so hot unnamed regions still stand out.
            info.start = address & ~0xFFFull;
            char label[MAX_PATH + 32];
            std::snprintf(label, sizeof(label), "%s+page_%llx", modName, static_cast<unsigned long long>(info.start));
            info.name = label;
        }
        return cache.emplace(address, std::move(info)).first->second;
    }

    // Captures one sample of `target` and unwinds it into frames[]; returns the frame count.
    int captureFrames(HANDLE target, std::vector<uint8_t> &stackCopy, uint64_t *frames)
    {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        size_t copied = 0u;
        if (SuspendThread(target) == static_cast<DWORD>(-1))
            return -1; // thread is gone
        if (GetThreadContext(target, &ctx))
        {
            SIZE_T got = 0;
            SIZE_T want = kStackCopyBytes;
            while (want >= 4096u)
            {
                if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(ctx.Rsp), stackCopy.data(), want, &got))
                    break;
                want /= 2u;
                got = 0;
            }
            copied = got;
        }
        ResumeThread(target);
        if (copied == 0u)
            return 0;

        // Rebase the copy so the unwinder reads our buffer instead of the live stack.
        const uint64_t origRsp = ctx.Rsp;
        const uint64_t copyBase = reinterpret_cast<uint64_t>(stackCopy.data());
        const uint64_t delta = copyBase - origRsp;
        auto inCopy = [&](uint64_t v) { return v >= origRsp && v < origRsp + copied; };
        ctx.Rsp += delta;
        if (inCopy(ctx.Rbp))
            ctx.Rbp += delta;

        int frameCount = 0;
        for (int depth = 0; depth < kMaxFrames; ++depth)
        {
            const uint64_t pc = ctx.Rip;
            if (pc == 0u)
                break;
            frames[frameCount++] = pc;
            if (ctx.Rsp < copyBase || ctx.Rsp + 8u > copyBase + copied)
                break;
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(pc, &imageBase, nullptr);
            if (fn == nullptr)
            {
                // Leaf function: return address is at RSP.
                ctx.Rip = *reinterpret_cast<uint64_t *>(ctx.Rsp);
                ctx.Rsp += 8u;
            }
            else
            {
                void *handlerData = nullptr;
                DWORD64 establisher = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, pc, fn, &ctx, &handlerData, &establisher, nullptr);
            }
            if (ctx.Rsp < copyBase || ctx.Rsp >= copyBase + copied)
                break;
            // A frame pointer restored from the copy refers to the live stack: rebase it.
            if (inCopy(ctx.Rbp))
                ctx.Rbp += delta;
        }
        return frameCount;
    }

    void samplerMain()
    {
        timeBeginPeriod(1);
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | (samplerLines() ? SYMOPT_LOAD_LINES : 0u));
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);

        std::vector<uint8_t> stackCopy(kStackCopyBytes);
        std::unordered_map<uint64_t, SymbolInfo> symbolCache;
        std::unordered_map<uint64_t, std::string> names;
        ULONGLONG lastReport = GetTickCount64();

        for (;;)
        {
            Sleep(1);
            // Held for the whole pass so registration can reuse the slot of a thread that exited.
            std::lock_guard<std::mutex> lock(g_targetsMutex);
            const size_t count = g_targetCount.load(std::memory_order_acquire);
            for (size_t t = 0; t < count; ++t)
            {
                Target &target = g_targets[t];
                if (target.handle == nullptr)
                    continue;
                if (WaitForSingleObject(target.handle, 0) == WAIT_OBJECT_0)
                {
                    CloseHandle(target.handle);
                    target.handle = nullptr;
                    continue;
                }
                uint64_t frames[kMaxFrames];
                const int frameCount = captureFrames(target.handle, stackCopy, frames);
                if (frameCount < 0)
                {
                    CloseHandle(target.handle);
                    target.handle = nullptr;
                    continue;
                }
                if (frameCount == 0)
                    continue;
                // PS2X_HOST_SAMPLE_SKIP=<text>: drop samples with a frame whose symbol contains <text>
                // (e.g. RasterizeInFlightBand, to see only the GS thread's serial work).
                static const char *s_skip = []() {
                    const char *v = std::getenv("PS2X_HOST_SAMPLE_SKIP");
                    return (v && v[0]) ? v : nullptr;
                }();
                if (s_skip)
                {
                    bool skip = false;
                    for (int i = 0; i < frameCount && !skip; ++i)
                        skip = resolve(symbolCache, i == 0 ? frames[i] : frames[i] - 1u).name.find(s_skip) != std::string::npos;
                    if (skip)
                        continue;
                }

                ++target.samples;
                uint64_t seen[kMaxFrames];
                int seenCount = 0;
                for (int i = 0; i < frameCount; ++i)
                {
                    // Return addresses point after the call; step back to stay inside the caller.
                    const uint64_t lookup = i == 0 ? frames[i] : frames[i] - 1u;
                    const SymbolInfo &info = resolve(symbolCache, lookup);
                    if (i == 0)
                    {
                        ++target.self[info.start];
                        if (samplerLines())
                        {
                            ++target.selfAddress[lookup];
                            const uint64_t exeBase = reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
                            if (SymGetModuleBase64(GetCurrentProcess(), lookup) != exeBase)
                            {
                                for (int c = 1; c < frameCount; ++c)
                                {
                                    if (SymGetModuleBase64(GetCurrentProcess(), frames[c] - 1u) == exeBase)
                                    {
                                        ++target.extCaller[frames[c] - 1u];
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    bool already = false;
                    for (int s = 0; s < seenCount; ++s)
                    {
                        if (seen[s] == info.start)
                        {
                            already = true;
                            break;
                        }
                    }
                    if (!already)
                    {
                        seen[seenCount++] = info.start;
                        ++target.inclusive[info.start];
                    }
                    if (names.find(info.start) == names.end())
                        names.emplace(info.start, info.name);
                }
            }

            const ULONGLONG now = GetTickCount64();
            if (now - lastReport < 5000u)
                continue;
            lastReport = now;
            for (size_t t = 0; t < count; ++t)
            {
                Target &target = g_targets[t];
                if (target.samples == 0u)
                    continue;
                auto dump = [&](const char *label, std::unordered_map<uint64_t, uint32_t> &counts, size_t limit) {
                    std::vector<std::pair<uint64_t, uint32_t>> sorted(counts.begin(), counts.end());
                    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
                    for (size_t i = 0; i < sorted.size() && i < limit; ++i)
                    {
                        std::fprintf(stderr, "[hsamp:%s] %s %5.1f%% %s\n", target.name.c_str(), label,
                                     100.0 * static_cast<double>(sorted[i].second) / static_cast<double>(target.samples),
                                     names[sorted[i].first].c_str());
                    }
                };
                std::fprintf(stderr, "[hsamp:%s] window samples=%u\n", target.name.c_str(), target.samples);
                dump("self", target.self, 25u);
                dump("incl", target.inclusive, 40u);
                if (samplerLines())
                {
                    // Self samples by source line (code inlined into one big function included).
                    std::unordered_map<std::string, uint32_t> byLine;
                    std::unordered_map<std::string, uint32_t> byCaller;
                    for (const auto &kv : target.extCaller)
                    {
                        IMAGEHLP_LINE64 line{};
                        line.SizeOfStruct = sizeof(line);
                        DWORD lineDisp = 0;
                        char key[512];
                        if (SymGetLineFromAddr64(GetCurrentProcess(), kv.first, &lineDisp, &line))
                        {
                            const char *file = std::strrchr(line.FileName, '\\');
                            std::snprintf(key, sizeof(key), "%s:%lu", file ? file + 1 : line.FileName, line.LineNumber);
                        }
                        else
                            std::snprintf(key, sizeof(key), "?%llx", static_cast<unsigned long long>(kv.first));
                        byCaller[key] += kv.second;
                    }
                    {
                        std::vector<std::pair<std::string, uint32_t>> sortedCallers(byCaller.begin(), byCaller.end());
                        std::sort(sortedCallers.begin(), sortedCallers.end(),
                                  [](const auto &a, const auto &b) { return a.second > b.second; });
                        for (size_t i = 0; i < sortedCallers.size() && i < 25u; ++i)
                            std::fprintf(stderr, "[hsamp:%s] ext-caller %5.1f%% %s\n", target.name.c_str(),
                                         100.0 * static_cast<double>(sortedCallers[i].second) / static_cast<double>(target.samples),
                                         sortedCallers[i].first.c_str());
                        target.extCaller.clear();
                    }
                    for (const auto &kv : target.selfAddress)
                    {
                        IMAGEHLP_LINE64 line{};
                        line.SizeOfStruct = sizeof(line);
                        DWORD lineDisp = 0;
                        char key[512];
                        if (SymGetLineFromAddr64(GetCurrentProcess(), kv.first, &lineDisp, &line))
                        {
                            const char *file = std::strrchr(line.FileName, '\\');
                            std::snprintf(key, sizeof(key), "%s:%lu", file ? file + 1 : line.FileName, line.LineNumber);
                        }
                        else
                            std::snprintf(key, sizeof(key), "?%llx", static_cast<unsigned long long>(kv.first));
                        byLine[key] += kv.second;
                    }
                    std::vector<std::pair<std::string, uint32_t>> sorted(byLine.begin(), byLine.end());
                    std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
                    for (size_t i = 0; i < sorted.size() && i < 60u; ++i)
                        std::fprintf(stderr, "[hsamp:%s] line %5.1f%% %s\n", target.name.c_str(),
                                     100.0 * static_cast<double>(sorted[i].second) / static_cast<double>(target.samples),
                                     sorted[i].first.c_str());
                    target.selfAddress.clear();
                }
                target.self.clear();
                target.inclusive.clear();
                target.samples = 0u;
            }
            std::fflush(stderr);
        }
    }
}

// Registers the calling thread for sampling under `name` (first call per thread only).
void ps2xHostSamplerRegisterThread(const char *name) noexcept
{
    mokcrash::initThread(name);
    if (!samplerEnabled())
        return;
    HANDLE self = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION | SYNCHRONIZE, FALSE, 0))
        return;
    {
        std::lock_guard<std::mutex> lock(g_targetsMutex);
        size_t index = g_targetCount.load(std::memory_order_relaxed);
        for (size_t t = 0; t < index; ++t)
        {
            if (g_targets[t].handle == nullptr)
            {
                index = t;
                break;
            }
        }
        if (index >= kMaxTargets)
        {
            CloseHandle(self);
            return;
        }
        Target &target = g_targets[index];
        target.handle = self;
        target.name = name ? name : "thread";
        target.samples = 0u;
        target.self.clear();
        target.inclusive.clear();
        if (index == g_targetCount.load(std::memory_order_relaxed))
            g_targetCount.store(index + 1u, std::memory_order_release);
    }
    std::fprintf(stderr, "[hsamp] sampling thread '%s' id=%lu\n", name ? name : "thread",
                 static_cast<unsigned long>(GetCurrentThreadId()));
    bool expected = false;
    if (g_samplerStarted.compare_exchange_strong(expected, true))
        std::thread(samplerMain).detach();
}

void ps2xHostSamplerRegisterEeThread() noexcept
{
    ps2xHostSamplerRegisterThread("ee");
}

// The EE, GS and raster threads must all keep up with real time: the raster workers share each batch, so one
// of them preempted by a background program (a browser tab took two cores in the training yard and the yard
// fell from 60 to ~53 vblanks/s) holds up the whole frame. They run above normal priority, and the process
// opts out of Windows' power throttling (EcoQoS), which otherwise parks a window that is not in front on the
// efficiency cores. PS2X_THREAD_PRIORITY=0 leaves both alone.
void ps2xHostTuneHotThread() noexcept
{
    static const bool enabled = []() {
        const char *v = std::getenv("PS2X_THREAD_PRIORITY");
        return !(v && v[0] == '0');
    }();
    if (!enabled)
        return;
    static std::once_flag processOnce;
    std::call_once(processOnce, []() {
        PROCESS_POWER_THROTTLING_STATE throttling{};
        throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        throttling.StateMask = 0; // never throttle execution speed
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof(throttling));

        // On hybrid CPUs (P-cores + E-cores) keep the whole process on the performance cores by default: a
        // raster band or the EE slice landing on an E-core holds up the frame (yard: 53 -> 57.6 vblanks/s
        // with the process on the P-cores). A CPU-set default is a preference the scheduler may still break
        // when those cores are all busy, unlike a hard affinity mask. PS2X_PCORES=0 leaves it alone.
        const char *pcores = std::getenv("PS2X_PCORES");
        if (pcores && pcores[0] == '0')
            return;
        ULONG length = 0;
        GetSystemCpuSetInformation(nullptr, 0, &length, GetCurrentProcess(), 0);
        if (length == 0)
            return;
        std::vector<uint8_t> buffer(length);
        auto *info = reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data());
        if (!GetSystemCpuSetInformation(info, length, &length, GetCurrentProcess(), 0))
            return;
        BYTE best = 0, worst = 0xFF;
        for (ULONG offset = 0; offset + sizeof(SYSTEM_CPU_SET_INFORMATION) <= length;)
        {
            const auto *e = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION *>(buffer.data() + offset);
            if (e->Size == 0)
                break;
            if (e->Type == CpuSetInformation)
            {
                best = e->CpuSet.EfficiencyClass > best ? e->CpuSet.EfficiencyClass : best;
                worst = e->CpuSet.EfficiencyClass < worst ? e->CpuSet.EfficiencyClass : worst;
            }
            offset += e->Size;
        }
        if (best == worst)
            return; // not a hybrid CPU
        std::vector<ULONG> ids;
        for (ULONG offset = 0; offset + sizeof(SYSTEM_CPU_SET_INFORMATION) <= length;)
        {
            const auto *e = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION *>(buffer.data() + offset);
            if (e->Size == 0)
                break;
            if (e->Type == CpuSetInformation && e->CpuSet.EfficiencyClass == best)
                ids.push_back(e->CpuSet.Id);
            offset += e->Size;
        }
        if (!ids.empty() && SetProcessDefaultCpuSets(GetCurrentProcess(), ids.data(), static_cast<ULONG>(ids.size())))
            std::fprintf(stderr, "[host] process kept on %zu performance-core CPUs (PS2X_PCORES=0 to disable)\n",
                         ids.size());
    });
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
}

#else

void ps2xHostSamplerRegisterThread(const char *) noexcept {}
void ps2xHostSamplerRegisterEeThread() noexcept {}
void ps2xHostTuneHotThread() noexcept {}

#endif
