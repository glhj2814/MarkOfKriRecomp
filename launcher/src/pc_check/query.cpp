#include "query.h"
#include "vk_min.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <intrin.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mokpc_check
{
namespace
{
    constexpr int kMissing = 10, kFailed = 11;
    constexpr wchar_t const *kWhat[] = {L"dxgi", L"d3d11", L"d3d12", L"vulkan"};

    // ---- The child ----

    // One record: fields with a tab between them, one write each, so that what was found before a crash is not lost.
    void say(const char *format, ...)
    {
        char b[1024];
        va_list ap;
        va_start(ap, format);
        const int n = std::vsnprintf(b, sizeof(b), format, ap);
        va_end(ap);
        DWORD done = 0;
        if (n > 0)
            WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, static_cast<DWORD>(std::min<int>(n, sizeof(b) - 1)), &done, nullptr);
    }

    // Printable ASCII only, 100 characters: names come from drivers.
    std::string clean(const char *s, size_t limit)
    {
        std::string out;
        for (size_t i = 0; i < limit && s[i] && out.size() < 100u; ++i)
            out.push_back(s[i] >= 0x20 && s[i] < 0x7F ? s[i] : '?');
        return out.empty() ? "?" : out;
    }

    // Only from Windows' own folder: nothing beside the exe is taken for a system DLL.
    HMODULE system(const wchar_t *name) { return LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32); }
    template <class T> T entry(HMODULE m, const char *name) { return reinterpret_cast<T>(reinterpret_cast<void *>(GetProcAddress(m, name))); }
    unsigned long long packed(LUID l) { return static_cast<unsigned long long>(static_cast<uint32_t>(l.HighPart)) << 32 | l.LowPart; }

    struct Listed { IDXGIAdapter1 *adapter; DXGI_ADAPTER_DESC1 desc; };
    int list(std::vector<Listed> &out)
    {
        const HMODULE m = system(L"dxgi.dll");
        const auto create = m ? entry<HRESULT(WINAPI *)(REFIID, void **)>(m, "CreateDXGIFactory1") : nullptr;
        if (!create)
            return kMissing;
        IDXGIFactory1 *factory = nullptr;
        if (FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))))
            return kFailed;
        IDXGIAdapter1 *a = nullptr;
        for (UINT i = 0; i < 16u && SUCCEEDED(factory->EnumAdapters1(i, &a)); ++i)
        {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            out.push_back({a, d});
        }
        return 0; // the process ends soon: nothing is released
    }
    bool software(const DXGI_ADAPTER_DESC1 &d) { return (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u; }

    int probeDxgi()
    {
        std::vector<Listed> all;
        if (const int r = list(all))
            return r;
        for (const Listed &l : all)
        {
            char name[512] = {};
            WideCharToMultiByte(CP_UTF8, 0, l.desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
            LARGE_INTEGER v{};
            l.adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v);
            say("adapter\t%llx\t%x\t%x\t%llu\t%llu\t%d\t%u.%u.%u.%u\t%s\n", packed(l.desc.AdapterLuid), l.desc.VendorId, l.desc.DeviceId,
                static_cast<unsigned long long>(l.desc.DedicatedVideoMemory), static_cast<unsigned long long>(l.desc.SharedSystemMemory), software(l.desc) ? 1 : 0,
                HIWORD(v.HighPart), LOWORD(v.HighPart), HIWORD(v.LowPart), LOWORD(v.LowPart), clean(name, sizeof(name)).c_str());
        }
        return 0;
    }

    // The card the game would take comes first.
    int hardware(std::vector<Listed> &all)
    {
        if (const int r = list(all))
            return r;
        std::stable_sort(all.begin(), all.end(), [](const Listed &a, const Listed &b) { return a.desc.DedicatedVideoMemory > b.desc.DedicatedVideoMemory; });
        all.erase(std::remove_if(all.begin(), all.end(), [](const Listed &l) { return software(l.desc); }), all.end());
        return 0;
    }

    int probeD3d11()
    {
        const HMODULE m = system(L"d3d11.dll");
        const auto create = m ? entry<PFN_D3D11_CREATE_DEVICE>(m, "D3D11CreateDevice") : nullptr;
        if (!create)
            return kMissing;
        std::vector<Listed> all;
        if (const int r = hardware(all))
            return r;
        for (const Listed &l : all)
        {
            const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
            ID3D11Device *device = nullptr;
            D3D_FEATURE_LEVEL got{};
            HRESULT hr = create(l.adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &device, &got, nullptr);
            if (FAILED(hr))
                hr = create(l.adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels + 1, 1, D3D11_SDK_VERSION, &device, &got, nullptr);
            D3D11_FEATURE_DATA_DOUBLES doubles{};
            D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
            if (SUCCEEDED(hr))
            {
                device->CheckFeatureSupport(D3D11_FEATURE_DOUBLES, &doubles, sizeof(doubles));
                device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options));
            }
            say("d3d11\t%llx\t%d\t%x\t%d\t%d\n", packed(l.desc.AdapterLuid), SUCCEEDED(hr) ? 1 : 0, SUCCEEDED(hr) ? got : 0,
                doubles.DoublePrecisionFloatShaderOps ? 1 : 0, options.ExtendedDoublesShaderInstructions ? 1 : 0);
        }
        return 0;
    }

    // Facts for a later renderer; nothing is decided with them.
    int probeD3d12()
    {
        const HMODULE m = system(L"d3d12.dll");
        const auto create = m ? entry<PFN_D3D12_CREATE_DEVICE>(m, "D3D12CreateDevice") : nullptr;
        if (!create)
            return kMissing;
        std::vector<Listed> all;
        if (const int r = hardware(all))
            return r;
        for (const Listed &l : all)
        {
            ID3D12Device *device = nullptr;
            D3D12_FEATURE_DATA_FEATURE_LEVELS levels{};
            uint32_t model = 0;
            D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
            D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1{};
            if (SUCCEEDED(create(l.adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
            {
                const D3D_FEATURE_LEVEL ask[] = {static_cast<D3D_FEATURE_LEVEL>(0xc200), D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
                levels.NumFeatureLevels = 5;
                levels.pFeatureLevelsRequested = ask;
                if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels)))) // an older Windows does not know 12_2
                {
                    levels.NumFeatureLevels = 4;
                    levels.pFeatureLevelsRequested = ask + 1;
                    device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels));
                }
                for (uint32_t want = 0x69; want >= 0x60 && !model; --want) // a runtime refuses numbers it does not know
                {
                    D3D12_FEATURE_DATA_SHADER_MODEL s{static_cast<D3D_SHADER_MODEL>(want)};
                    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &s, sizeof(s))))
                        model = s.HighestShaderModel;
                }
                device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
                device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1, sizeof(options1));
            }
            say("d3d12\t%llx\t%d\t%x\t%x\t%d\t%d\n", packed(l.desc.AdapterLuid), device ? 1 : 0, levels.MaxSupportedFeatureLevel, model,
                options.DoublePrecisionFloatShaderOps ? 1 : 0, options1.Int64ShaderOps ? 1 : 0);
        }
        return 0;
    }

    int probeVulkan()
    {
        using namespace vkmin;
        const HMODULE m = system(L"vulkan-1.dll");
        const auto proc = m ? entry<GetInstanceProcAddr>(m, "vkGetInstanceProcAddr") : nullptr;
        if (!proc)
            return kMissing;
        const auto get = [&](Handle instance, const char *name, auto &f) { return (f = reinterpret_cast<std::decay_t<decltype(f)>>(proc(instance, name))) != nullptr; };
        int(__stdcall * enumerateVersion)(uint32_t *) = nullptr;
        int(__stdcall * instanceExtensions)(const char *, uint32_t *, Extension *) = nullptr;
        int(__stdcall * createInstance)(const InstanceCreateInfo *, const void *, Handle *) = nullptr;
        uint32_t loader = 1u << 22; // a loader without the question is a 1.0 one
        if (get(nullptr, "vkEnumerateInstanceVersion", enumerateVersion))
            enumerateVersion(&loader);
        if (!get(nullptr, "vkEnumerateInstanceExtensionProperties", instanceExtensions) || !get(nullptr, "vkCreateInstance", createInstance))
            return kFailed;
        uint32_t n = 0;
        instanceExtensions(nullptr, &n, nullptr);
        std::vector<Extension> exts(n);
        instanceExtensions(nullptr, &n, exts.data());
        const auto has = [&exts](const char *name) {
            return std::any_of(exts.begin(), exts.end(), [name](const Extension &e) { return std::strcmp(e.name, name) == 0; });
        };
        const bool surface = has("VK_KHR_surface") && has("VK_KHR_win32_surface");
        const char *const wanted[] = {"VK_KHR_surface", "VK_KHR_win32_surface"};
        const ApplicationInfo app{kApplicationInfo, nullptr, "Mark of Kri", 0, "PC check", 0, std::min(loader, (1u << 22) | (3u << 12))};
        InstanceCreateInfo ici{kInstanceCreateInfo};
        ici.app = &app;
        ici.extCount = surface ? 2u : 0u;
        ici.exts = wanted;
        Handle instance = nullptr;
        const int made = createInstance(&ici, nullptr, &instance);
        say("vulkan\t%u\t%d\t%d\n", loader, made == 0 ? 1 : 0, surface ? 1 : 0);
        if (made != 0)
            return 0;

        int(__stdcall * enumerateGpus)(Handle, uint32_t *, Handle *) = nullptr;
        void(__stdcall * properties)(Handle, Block *) = nullptr;
        void(__stdcall * features)(Handle, Block *) = nullptr;
        void(__stdcall * oldProperties)(Handle, void *) = nullptr;
        void(__stdcall * memory)(Handle, Memory *) = nullptr;
        void(__stdcall * families)(Handle, uint32_t *, QueueFamily *) = nullptr;
        int(__stdcall * deviceExtensions)(Handle, const char *, uint32_t *, Extension *) = nullptr;
        uint32_t(__stdcall * presents)(Handle, uint32_t) = nullptr;
        int(__stdcall * createDevice)(Handle, const DeviceCreateInfo *, const void *, Handle *) = nullptr;
        if (!get(instance, "vkEnumeratePhysicalDevices", enumerateGpus) || !get(instance, "vkGetPhysicalDeviceProperties", oldProperties) ||
            !get(instance, "vkGetPhysicalDeviceMemoryProperties", memory) || !get(instance, "vkGetPhysicalDeviceQueueFamilyProperties", families) ||
            !get(instance, "vkEnumerateDeviceExtensionProperties", deviceExtensions) || !get(instance, "vkCreateDevice", createDevice))
            return kFailed;
        get(instance, "vkGetPhysicalDeviceProperties2", properties);
        get(instance, "vkGetPhysicalDeviceFeatures2", features);
        get(instance, "vkGetPhysicalDeviceWin32PresentationSupportKHR", presents);
        Handle gpus[16] = {};
        n = 16;
        if (enumerateGpus(instance, &n, gpus) < 0)
            n = 0;
        for (uint32_t i = 0; i < n; ++i)
        {
            static Block p, f, f13, f12, p11, accel, ray;
            p = {kProperties2};
            oldProperties(gpus[i], reinterpret_cast<uint8_t *>(&p) + kApi);
            const bool v13 = p.u32(kApi) >= ((1u << 22) | (3u << 12)) && properties && features;
            uint32_t count = 0;
            deviceExtensions(gpus[i], nullptr, &count, nullptr);
            exts.assign(count, {});
            deviceExtensions(gpus[i], nullptr, &count, exts.data());
            const bool rayExt = has("VK_KHR_ray_query") && has("VK_KHR_acceleration_structure") && has("VK_KHR_deferred_host_operations");
            f13 = {kVulkan13Features};
            f12 = {kVulkan12Features, &f13};
            f = {kFeatures2, &f12};
            p11 = {kVulkan11Properties};
            ray = {kRayQueryFeatures};
            accel = {kAccelerationFeatures, &ray};
            if (v13) // older drivers do not know these structures
            {
                if (rayExt)
                    f13.pNext = &accel;
                features(gpus[i], &f);
                p = {kProperties2, &p11};
                properties(gpus[i], &p);
            }
            Memory mem{};
            memory(gpus[i], &mem);
            uint64_t local = 0;
            for (uint32_t h = 0; h < mem.heapCount && h < 16u; ++h)
                if (mem.heaps[h].flags & 1u)
                    local = std::max(local, mem.heaps[h].size);
            uint32_t q = 0;
            families(gpus[i], &q, nullptr);
            std::vector<QueueFamily> qf(q);
            families(gpus[i], &q, qf.data());
            uint32_t gfx = UINT32_MAX, comp = UINT32_MAX;
            for (uint32_t k = 0; k < q; ++k)
            {
                if ((qf[k].flags & 3u) == 3u && gfx == UINT32_MAX)
                    gfx = k;
                if ((qf[k].flags & 3u) == 2u && qf[k].timestampBits != 0u && comp == UINT32_MAX)
                    comp = k;
            }
            const uint32_t gfxQueues = gfx == UINT32_MAX ? 0u : qf[gfx].count, compQueues = comp == UINT32_MAX ? 0u : qf[comp].count;
            const bool fg = f.u32(kExtendedFormats) && f.u32(kReadWithoutFormat) && f.u32(kWriteWithoutFormat) && (p11.u32(kSubgroupOps) & kSubgroups) == kSubgroups;
            const bool push = has("VK_KHR_push_descriptor"), swap = has("VK_KHR_swapchain");
            const bool shows = surface && presents && gfx != UINT32_MAX && presents(gpus[i], gfx) != 0u;
            say("gpu\t%u\t%x\t%x\t%u\t%u\t%u\t%llx\t%llu\t%d\t%d\t%d\t%d\t%d\t%u\t%u\t%u\t%u\t%u\t%d\t%d\t%d\t%u\t%u\t%d\t%d\t%d\t%s\n", i, p.u32(kVendor), p.u32(kDevice),
                p.u32(kApi), p.u32(kDriver), p.u32(kType), p11.u32(kLuidValid) ? static_cast<unsigned long long>(p11.u64(kLuid)) : 0ull,
                static_cast<unsigned long long>(local), f.u32(kFloat64) != 0, f.u32(kInt64) != 0, f13.u32(kSync2) != 0, f13.u32(kDynamicRendering) != 0,
                f12.u32(kTimeline) != 0, p.u32(kInvocations), p.u32(kGroupSize), p.u32(kGroupSize + 4), p.u32(kSharedMemory), p.u32(kStorageRange), push, swap,
                shows, gfxQueues, compQueues, fg, rayExt, ray.u32(kFirstFlag) && accel.u32(kFirstFlag) && f12.u32(kBufferAddress),
                clean(reinterpret_cast<const char *>(&p) + kName, 256).c_str());

            // Make a device with the game's features, as it does itself. One graphics queue is enough for the question.
            if (!v13 || !f.u32(kFloat64) || !f.u32(kInt64) || !f13.u32(kSync2) || !f13.u32(kDynamicRendering) || !f12.u32(kTimeline) || !push || !swap || !gfxQueues)
                continue;
            f13 = {kVulkan13Features};
            f13.set(kSync2), f13.set(kDynamicRendering);
            f12 = {kVulkan12Features, &f13};
            f12.set(kTimeline);
            f = {kFeatures2, &f12};
            f.set(kFloat64), f.set(kInt64);
            const float priority = 1.0f;
            QueueCreateInfo qci{kDeviceQueueCreateInfo};
            qci.family = gfx, qci.count = 1, qci.priorities = &priority;
            const char *const names[] = {"VK_KHR_push_descriptor", "VK_KHR_swapchain"};
            DeviceCreateInfo dci{kDeviceCreateInfo, &f};
            dci.queueInfoCount = 1, dci.queueInfos = &qci, dci.extCount = 2, dci.exts = names;
            Handle device = nullptr;
            say("vkdevice\t%u\t%d\n", i, createDevice(gpus[i], &dci, nullptr, &device) == 0 ? 1 : 0);
        }
        return 0;
    }

    // ---- The parent ----

    struct Child
    {
        HANDLE process = nullptr, read = nullptr;
        std::string text;
        Probe state = Probe::Failed;
    };

    void start(Child &c, HANDLE job, const wchar_t *what, const std::wstring &fault)
    {
        wchar_t exe[32768];
        const DWORD length = GetModuleFileNameW(nullptr, exe, 32768);
        if (length == 0 || length >= 32768)
            return;
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE write = nullptr;
        if (!CreatePipe(&c.read, &write, &sa, 1u << 16))
            return;
        SetHandleInformation(c.read, HANDLE_FLAG_INHERIT, 0);
        std::wstring command = L"\"" + std::wstring(exe) + L"\" --probe " + what;
        if (fault.rfind(std::wstring(what) + L"=", 0) == 0)
            command += L" --test-fault " + fault;
        // The child gets this one handle and no other.
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        std::vector<char> room(size);
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdOutput = write;
        si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(room.data());
        PROCESS_INFORMATION pi{};
        if (InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size) &&
            UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &write, sizeof(write), nullptr, nullptr) &&
            CreateProcessW(exe, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &si.StartupInfo, &pi))
        {
            AssignProcessToJobObject(job, pi.hProcess); // ends with the parent, whatever happens
            ResumeThread(pi.hThread);
            CloseHandle(pi.hThread);
            c.process = pi.hProcess;
        }
        CloseHandle(write);
    }

    void drain(Child &c) // never waits, also when a stuck child still holds the other end
    {
        DWORD ready = 0;
        char b[4096];
        while (c.read && PeekNamedPipe(c.read, nullptr, 0, nullptr, &ready, nullptr) && ready)
        {
            DWORD got = 0;
            if (!ReadFile(c.read, b, std::min<DWORD>(ready, sizeof(b)), &got, nullptr) || c.text.size() > (1u << 20))
                break;
            c.text.append(b, got);
        }
    }

    std::vector<std::string> fields(const std::string &line)
    {
        std::vector<std::string> out;
        size_t at = 0;
        for (size_t end; (end = line.find('\t', at)) != std::string::npos; at = end + 1)
            out.push_back(line.substr(at, end - at));
        out.push_back(line.substr(at));
        return out;
    }
    uint64_t dec(const std::string &s) { return std::strtoull(s.c_str(), nullptr, 10); }
    uint64_t hex(const std::string &s) { return std::strtoull(s.c_str(), nullptr, 16); }

    void take(Facts &f, const std::string &text)
    {
        size_t at = 0;
        for (size_t end; (end = text.find('\n', at)) != std::string::npos; at = end + 1) // half a line at the end is left out
        {
            const std::vector<std::string> v = fields(text.substr(at, end - at));
            const auto adapter = [&f, &v]() -> Adapter * {
                for (Adapter &a : f.adapters)
                    if (a.luid == hex(v[1]))
                        return &a;
                return nullptr;
            };
            if (v[0] == "adapter" && v.size() == 9)
            {
                Adapter a;
                a.luid = hex(v[1]), a.vendor = static_cast<uint32_t>(hex(v[2])), a.device = static_cast<uint32_t>(hex(v[3]));
                a.dedicatedBytes = dec(v[4]), a.sharedBytes = dec(v[5]), a.software = v[6] == "1", a.driver = v[7], a.name = v[8];
                f.adapters.push_back(a);
            }
            else if (v[0] == "d3d11" && v.size() == 6)
            {
                if (Adapter *a = adapter())
                    a->d3d11Tried = true, a->d3d11Device = v[2] == "1", a->d3d11Level = static_cast<uint32_t>(hex(v[3])), a->doubles = v[4] == "1", a->extendedDoubles = v[5] == "1";
            }
            else if (v[0] == "d3d12" && v.size() == 7)
            {
                if (Adapter *a = adapter())
                    a->d3d12Tried = true, a->d3d12Device = v[2] == "1", a->d3d12Level = static_cast<uint32_t>(hex(v[3])), a->shaderModel = static_cast<uint32_t>(hex(v[4])),
                    a->d3d12Doubles = v[5] == "1", a->d3d12Int64 = v[6] == "1";
            }
            else if (v[0] == "vulkan" && v.size() == 4)
                f.vulkanLoader = static_cast<uint32_t>(dec(v[1])), f.vulkanInstance = v[2] == "1", f.vulkanSurface = v[3] == "1";
            else if (v[0] == "gpu" && v.size() == 28)
            {
                VulkanGpu g;
                const auto num = [&v](size_t i) { return static_cast<uint32_t>(dec(v[i])); };
                const auto yes = [&v](size_t i) { return v[i] == "1"; };
                g.vendor = static_cast<uint32_t>(hex(v[2])), g.device = static_cast<uint32_t>(hex(v[3])), g.api = num(4), g.driver = num(5), g.type = num(6);
                g.luid = hex(v[7]), g.localBytes = dec(v[8]);
                g.float64 = yes(9), g.int64 = yes(10), g.sync2 = yes(11), g.dynamicRendering = yes(12), g.timeline = yes(13);
                g.invocations = num(14), g.groupX = num(15), g.groupY = num(16), g.sharedMemory = num(17), g.storageRange = num(18);
                g.pushDescriptor = yes(19), g.swapchain = yes(20), g.presents = yes(21), g.graphicsQueues = num(22), g.computeQueues = num(23);
                g.frameGeneration = yes(24), g.rayExtensions = yes(25), g.rayFeatures = yes(26), g.name = v[27];
                f.gpus.push_back(g);
            }
            else if (v[0] == "vkdevice" && v.size() == 3 && dec(v[1]) < f.gpus.size())
                f.gpus[dec(v[1])].deviceTried = true, f.gpus[dec(v[1])].deviceMade = v[2] == "1";
        }
    }
}

int runProbe(const std::wstring &what, const std::wstring &fault)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    if (fault == what + L"=missing")
        return kMissing;
    if (fault == what + L"=hang")
        Sleep(INFINITE);
    if (fault == what + L"=crash")
        *reinterpret_cast<volatile int *>(static_cast<uintptr_t>(8)) = 1;
    return what == kWhat[0] ? probeDxgi() : what == kWhat[1] ? probeD3d11() : what == kWhat[2] ? probeD3d12() : what == kWhat[3] ? probeVulkan() : 2;
}

Facts query(unsigned limitMs, const std::wstring &fault)
{
    Facts f;
    RTL_OSVERSIONINFOW os{sizeof(os)};
    if (const HMODULE nt = GetModuleHandleW(L"ntdll.dll")) // the true version, whatever the manifest says
        if (const auto version = entry<LONG(WINAPI *)(RTL_OSVERSIONINFOW *)>(nt, "RtlGetVersion"); version && version(&os) == 0)
            f.winMajor = os.dwMajorVersion, f.winMinor = os.dwMinorVersion, f.winBuild = os.dwBuildNumber;
    USHORT process = 0, native = 0;
    if (const auto wow = entry<BOOL(WINAPI *)(HANDLE, USHORT *, USHORT *)>(GetModuleHandleW(L"kernel32.dll"), "IsWow64Process2"))
        f.arm64 = wow(GetCurrentProcess(), &process, &native) && native == IMAGE_FILE_MACHINE_ARM64;
    f.remoteSession = GetSystemMetrics(SM_REMOTESESSION) != 0;
    int id[4] = {};
    __cpuid(id, 1);
    if (id[2] & (1 << 31)) // also set on a normal PC whose Windows runs on Hyper-V: that one may create partitions
    {
        __cpuid(id, 0x40000000);
        const bool hyperV = id[1] == 0x7263694D;
        __cpuid(id, 0x40000003);
        f.hypervisorGuest = !(hyperV && (id[1] & 1));
    }
    f.processors = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    MEMORYSTATUSEX memory{sizeof(memory)};
    if (GlobalMemoryStatusEx(&memory))
        f.memoryBytes = memory.ullTotalPhys;

    const HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    Child children[4];
    for (int i = 0; i < 4; ++i)
        start(children[i], job, kWhat[i], fault);
    const ULONGLONG end = GetTickCount64() + limitMs;
    for (Child &c : children)
    {
        if (!c.process)
            continue;
        const ULONGLONG now = GetTickCount64();
        if (WaitForSingleObject(c.process, now < end ? static_cast<DWORD>(end - now) : 0) != WAIT_OBJECT_0)
            c.state = Probe::TimedOut;
        else
        {
            DWORD code = 0;
            GetExitCodeProcess(c.process, &code);
            c.state = code == 0 ? Probe::Ok : code == kMissing ? Probe::Missing : code >= 0xC0000000u ? Probe::Crashed : Probe::Failed;
        }
        drain(c);
    }
    TerminateJobObject(job, 1); // not waited for: a process stuck in a driver may take its time to go
    for (const Child &c : children)
        take(f, c.text); // the adapters first: the others refer to them
    f.dxgi = children[0].state, f.d3d11 = children[1].state, f.d3d12 = children[2].state, f.vulkan = children[3].state;
    return f;
}
}
