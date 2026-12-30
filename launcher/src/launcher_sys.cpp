// Mark of Kri launcher: Windows-specific helpers.
#include "launcher_sys.h"
#include "launcher_core.h"

#include <windows.h>
#include <commdlg.h>
#include <dxgi1_6.h>
#include "mok_presets_query.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cwctype>

namespace mokl
{
fs::path exeDirectory()
{
    std::wstring buf(MAX_PATH, L'\0');
    for (;;)
    {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n < buf.size())
        {
            buf.resize(n);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    return fs::path(buf).parent_path();
}

// ---------------------------------------------------------------------------------------------
// Vulkan probe: just enough of the Vulkan C API, declared here, to list the GPUs.
// ---------------------------------------------------------------------------------------------
namespace
{
#define MOKL_VKAPI __stdcall
typedef struct VkInstance_T *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef void(MOKL_VKAPI *PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction(MOKL_VKAPI *PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
struct VkApplicationInfo
{
    int sType; // 0
    const void *pNext;
    const char *pApplicationName;
    uint32_t applicationVersion;
    const char *pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
};
struct VkInstanceCreateInfo
{
    int sType; // 1
    const void *pNext;
    uint32_t flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
};
// Leading part of VkPhysicalDeviceProperties (the full struct is read into a larger buffer).
struct VkPhysicalDevicePropertiesHead
{
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType; // 1 integrated, 2 discrete, 3 virtual, 4 CPU
    char deviceName[256];
};
typedef int(MOKL_VKAPI *PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef void(MOKL_VKAPI *PFN_vkDestroyInstance)(VkInstance, const void *);
typedef int(MOKL_VKAPI *PFN_vkEnumerateInstanceVersion)(uint32_t *);
typedef int(MOKL_VKAPI *PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
typedef void(MOKL_VKAPI *PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, void *);
struct VkExtensionProperties
{
    char extensionName[256];
    uint32_t specVersion;
};
typedef int(MOKL_VKAPI *PFN_vkEnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char *, uint32_t *, VkExtensionProperties *);
struct VkPhysicalDeviceMemoryProperties
{
    uint32_t memoryTypeCount;
    struct
    {
        uint32_t propertyFlags, heapIndex;
    } memoryTypes[32];
    uint32_t memoryHeapCount;
    struct
    {
        uint64_t size;
        uint32_t flags; // 1 = the graphics card's own memory
    } memoryHeaps[16];
};
typedef void(MOKL_VKAPI *PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *);
// VkPhysicalDeviceRayQueryFeaturesKHR and VkPhysicalDeviceAccelerationStructureFeaturesKHR (the first flag of each is the one needed).
struct VkFeatures
{
    int sType;
    void *pNext;
    uint32_t flags[64];
};
typedef void(MOKL_VKAPI *PFN_vkGetPhysicalDeviceFeatures2)(VkPhysicalDevice, VkFeatures *);
constexpr int kFeatures2 = 1000059000, kRayQueryFeatures = 1000348013, kAccelerationFeatures = 1000150013;

constexpr uint32_t vkMakeVersion(uint32_t major, uint32_t minor) { return (major << 22) | (minor << 12); }
// The Vulkan presenter plan (agents/vulkan.md) uses Vulkan 1.3 (dynamic rendering).
constexpr uint32_t kMinVulkanVersion = vkMakeVersion(1, 3);

struct RawProbe
{
    int stage = 0; // 0 no loader, 1 no instance, 2 no device, 3 too old, 4 ok
    uint32_t bestVersion = 0;
    char name[256] = {};
    int rayQuery = 0; // 0 no extension, 1 not switched on by the driver, 2 yes
};

int probeRayQuery(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd)
{
    auto enumExts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(gipa(inst, "vkEnumerateDeviceExtensionProperties"));
    auto features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(inst, "vkGetPhysicalDeviceFeatures2"));
    static VkExtensionProperties exts[1024];
    uint32_t count = 1024;
    if (!enumExts || !features || enumExts(pd, nullptr, &count, exts) < 0)
        return 0;
    int found = 0;
    for (uint32_t i = 0; i < count && i < 1024; ++i)
        for (const char *want : {"VK_KHR_ray_query", "VK_KHR_acceleration_structure", "VK_KHR_deferred_host_operations"})
            found += strcmp(exts[i].extensionName, want) == 0;
    if (found != 3)
        return 0;
    static VkFeatures ray, accel, all;
    ray = {kRayQueryFeatures, nullptr, {}};
    accel = {kAccelerationFeatures, &ray, {}};
    all = {kFeatures2, &accel, {}};
    features(pd, &all);
    return ray.flags[0] && accel.flags[0] ? 2 : 1;
}

// No C++ objects with destructors here, so a crashing driver can be caught with SEH.
void probeVulkanRaw(RawProbe &r)
{
    HMODULE lib = LoadLibraryW(L"vulkan-1.dll");
    if (!lib)
        return;
    auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(reinterpret_cast<void *>(GetProcAddress(lib, "vkGetInstanceProcAddr")));
    if (!gipa)
        return;
    r.stage = 1;
    auto createInstance = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
    auto enumVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(gipa(nullptr, "vkEnumerateInstanceVersion"));
    uint32_t instVersion = vkMakeVersion(1, 0);
    if (enumVersion)
        enumVersion(&instVersion);
    if (!createInstance)
        return;
    VkApplicationInfo app = {0, nullptr, "Mark of Kri launcher", 1, "none", 0, std::min(instVersion, kMinVulkanVersion)};
    VkInstanceCreateInfo ci = {1, nullptr, 0, &app, 0, nullptr, 0, nullptr};
    VkInstance inst = nullptr;
    if (createInstance(&ci, nullptr, &inst) != 0 || !inst)
        return;
    r.stage = 2;
    auto destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
    auto enumDevices = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
    auto getProps = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(inst, "vkGetPhysicalDeviceProperties"));
    VkPhysicalDevice devices[16] = {};
    uint32_t count = 16;
    if (enumDevices && getProps && enumDevices(inst, &count, devices) >= 0)
    {
        alignas(16) static unsigned char props[8192]; // VkPhysicalDeviceProperties is about 824 bytes
        auto getMemory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa(inst, "vkGetPhysicalDeviceMemoryProperties"));
        static VkPhysicalDeviceMemoryProperties memory;
        uint64_t bestBytes = 0;
        int bestScore = -1;
        for (uint32_t i = 0; i < count && i < 16; ++i)
        {
            memset(props, 0, sizeof(props));
            getProps(devices[i], props);
            const auto *h = reinterpret_cast<const VkPhysicalDevicePropertiesHead *>(props);
            if (h->deviceType == 4) // software (CPU) Vulkan does not count
                continue;
            const int score = (h->apiVersion >= kMinVulkanVersion ? 10 : 0) + (h->deviceType == 2 ? 2 : h->deviceType == 1 ? 1 : 0);
            uint64_t bytes = 0; // two alike: the one with more memory, as the game chooses
            memset(&memory, 0, sizeof(memory));
            if (getMemory)
                getMemory(devices[i], &memory);
            for (uint32_t m = 0; m < memory.memoryHeapCount && m < 16; ++m)
                if ((memory.memoryHeaps[m].flags & 1u) && memory.memoryHeaps[m].size > bytes)
                    bytes = memory.memoryHeaps[m].size;
            if (score > bestScore || (score == bestScore && bytes > bestBytes))
            {
                bestScore = score;
                bestBytes = bytes;
                r.rayQuery = probeRayQuery(gipa, inst, devices[i]);
                r.bestVersion = h->apiVersion;
                memcpy(r.name, h->deviceName, sizeof(r.name) - 1);
                r.name[sizeof(r.name) - 1] = 0;
                r.stage = h->apiVersion >= kMinVulkanVersion && instVersion >= kMinVulkanVersion ? 4 : 3;
            }
        }
    }
    if (destroyInstance)
        destroyInstance(inst, nullptr);
}

bool probeVulkanGuarded(RawProbe &r)
{
    __try
    {
        probeVulkanRaw(r);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}
} // namespace

VulkanProbe probeVulkan()
{
    VulkanProbe out;
    const char *fake = std::getenv("MOKL_FAKE_NO_VULKAN"); // for testing the greyed-out state
    if (fake && fake[0] == '1')
    {
        out.reason = "No Vulkan driver found (MOKL_FAKE_NO_VULKAN=1). Update your graphics driver.";
        return out;
    }
    RawProbe r;
    if (!probeVulkanGuarded(r))
    {
        out.reason = "The Vulkan driver crashed while being checked. Update your graphics driver.";
        return out;
    }
    switch (r.stage)
    {
    case 0: out.reason = "No Vulkan driver is installed (vulkan-1.dll not found). Update your graphics driver."; break;
    case 1: out.reason = "The Vulkan driver could not start. Update your graphics driver."; break;
    case 2: out.reason = "No graphics card with Vulkan support was found."; break;
    case 3:
    {
        char b[400];
        std::snprintf(b, sizeof(b), "%s supports Vulkan %u.%u; Vulkan 1.3 is needed. Update your graphics driver.",
                      r.name, r.bestVersion >> 22, (r.bestVersion >> 12) & 0x3ff);
        out.reason = b;
        out.deviceName = r.name;
        break;
    }
    default:
        out.available = true;
        out.deviceName = r.name;
        break;
    }
    const char *noRays = std::getenv("MOKL_FAKE_NO_RAY_QUERY"); // for testing the greyed-out state
    if (noRays && noRays[0] == '1')
        r.rayQuery = 0;
    if (r.rayQuery == 0)
        out.rayTracingReason = out.deviceName + " or its driver has no ray tracing (Vulkan ray query).";
    else if (r.rayQuery == 1)
        out.rayTracingReason = "The driver of " + out.deviceName + " has ray tracing switched off. Update your graphics driver.";
    return out;
}

// ---------------------------------------------------------------------------------------------
namespace
{
std::string narrow(const wchar_t *w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1)
        WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}
template <class T> void release(T *&p)
{
    if (p)
        p->Release();
    p = nullptr;
}
} // namespace

std::string gpuIdentity(std::string *displayName)
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))))
        return "unknown";
    std::string id = "unknown";
    IDXGIAdapter1 *adapter = nullptr;
    if (SUCCEEDED(factory->EnumAdapters1(0, &adapter)))
    {
        DXGI_ADAPTER_DESC1 d = {};
        adapter->GetDesc1(&d);
        LARGE_INTEGER umd = {};
        adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd);
        char b[128];
        std::snprintf(b, sizeof(b), "%04x:%04x:%u.%u.%u.%u", d.VendorId, d.DeviceId, HIWORD(umd.HighPart),
                      LOWORD(umd.HighPart), HIWORD(umd.LowPart), LOWORD(umd.LowPart));
        id = b;
        if (displayName)
            *displayName = narrow(d.Description);
        release(adapter);
    }
    release(factory);
    return id;
}

int windowsHdrState()
{
    IDXGIFactory1 *factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(&factory))))
        return -1;
    int state = -1;
    IDXGIAdapter1 *adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a)
    {
        IDXGIOutput *output = nullptr;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o)
        {
            IDXGIOutput6 *o6 = nullptr;
            if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void **>(&o6))))
            {
                DXGI_OUTPUT_DESC1 d = {};
                if (SUCCEEDED(o6->GetDesc1(&d)))
                {
                    if (d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                        state = 1;
                    else if (state < 0)
                        state = 0;
                }
                release(o6);
            }
            release(output);
        }
        release(adapter);
    }
    release(factory);
    return state;
}

// ---------------------------------------------------------------------------------------------
// Child processes
// ---------------------------------------------------------------------------------------------
struct ChildProcess::State
{
    HANDLE process = nullptr;
    HANDLE readPipe = nullptr;
    std::atomic<bool> running{true};
    std::atomic<unsigned long> exitCode{STILL_ACTIVE};
    std::mutex mutex;
    std::string output;
    ~State()
    {
        if (readPipe)
            CloseHandle(readPipe);
        if (process)
            CloseHandle(process);
    }
};

namespace
{
std::wstring upper(std::wstring s)
{
    for (wchar_t &c : s)
        c = static_cast<wchar_t>(std::towupper(c));
    return s;
}
// Environment block: the launcher's own, with the given variables replaced or added.
std::vector<wchar_t> makeEnvironment(const std::vector<std::pair<std::wstring, std::wstring>> &extra)
{
    std::vector<std::wstring> entries;
    if (wchar_t *env = GetEnvironmentStringsW())
    {
        for (const wchar_t *p = env; *p; p += wcslen(p) + 1)
        {
            std::wstring e = p;
            const size_t eq = e.find(L'=', 1); // entries like "=C:=C:\" start with '='
            bool replaced = false;
            if (eq != std::wstring::npos)
                for (const auto &kv : extra)
                    if (upper(e.substr(0, eq)) == upper(kv.first))
                        replaced = true;
            if (!replaced)
                entries.push_back(e);
        }
        FreeEnvironmentStringsW(env);
    }
    for (const auto &kv : extra)
        entries.push_back(kv.first + L"=" + kv.second);
    std::vector<wchar_t> block;
    for (const std::wstring &e : entries)
    {
        block.insert(block.end(), e.begin(), e.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}
std::string lastErrorText(const char *what)
{
    const DWORD err = GetLastError();
    wchar_t *msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   err, 0, reinterpret_cast<wchar_t *>(&msg), 0, nullptr);
    std::string s = std::string(what) + ": " + (msg ? narrow(msg) : std::to_string(err));
    if (msg)
        LocalFree(msg);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
        s.pop_back();
    return s;
}
} // namespace

bool ChildProcess::start(const std::wstring &commandLine, const fs::path &workDir,
                         const std::vector<std::pair<std::wstring, std::wstring>> &env, const fs::path &logFile,
                         std::string &error)
{
    auto st = std::make_shared<State>();
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE writeEnd = nullptr;
    if (logFile.empty())
    {
        if (!CreatePipe(&st->readPipe, &writeEnd, &sa, 0))
        {
            error = lastErrorText("CreatePipe");
            return false;
        }
        SetHandleInformation(st->readPipe, HANDLE_FLAG_INHERIT, 0);
    }
    else
    {
        writeEnd = CreateFileW(logFile.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (writeEnd == INVALID_HANDLE_VALUE)
        {
            error = lastErrorText("cannot create the log file");
            return false;
        }
    }
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = writeEnd;
    si.hStdError = writeEnd;
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> envBlock = makeEnvironment(env);
    std::wstring cmd = commandLine; // CreateProcessW may write to it
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW,
                                   envBlock.data(), workDir.empty() ? nullptr : workDir.c_str(), &si, &pi);
    if (!ok)
        error = lastErrorText("cannot start the game");
    CloseHandle(writeEnd); // the child holds its own copy
    if (nul != INVALID_HANDLE_VALUE)
        CloseHandle(nul);
    if (!ok)
        return false;
    CloseHandle(pi.hThread);
    st->process = pi.hProcess;
    m_state = st;
    std::thread([st] {
        if (st->readPipe)
        {
            char buf[4096];
            DWORD n = 0;
            while (ReadFile(st->readPipe, buf, sizeof(buf), &n, nullptr) && n > 0)
            {
                std::lock_guard<std::mutex> lock(st->mutex);
                st->output.append(buf, n);
            }
        }
        WaitForSingleObject(st->process, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(st->process, &code);
        st->exitCode.store(code);
        st->running.store(false);
    }).detach();
    return true;
}

bool ChildProcess::running() const { return m_state && m_state->running.load(); }
unsigned long ChildProcess::exitCode() const { return m_state ? m_state->exitCode.load() : 0; }
std::string ChildProcess::output() const
{
    if (!m_state)
        return {};
    std::lock_guard<std::mutex> lock(m_state->mutex);
    return m_state->output;
}
void ChildProcess::kill()
{
    if (m_state && m_state->running.load())
        TerminateProcess(m_state->process, 1);
}
bool ChildProcess::wait(unsigned timeoutMs)
{
    if (!m_state)
        return true;
    const ULONGLONG end = GetTickCount64() + timeoutMs;
    while (m_state->running.load())
    {
        if (GetTickCount64() > end)
            return false;
        Sleep(10);
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
fs::path browseForIso(void *ownerHwnd, const fs::path &current)
{
    wchar_t file[4096] = {};
    std::wstring initialDir;
    if (!current.empty())
    {
        wcsncpy_s(file, current.filename().c_str(), _TRUNCATE);
        initialDir = current.parent_path().wstring();
    }
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = static_cast<HWND>(ownerHwnd);
    ofn.lpstrFilter = L"PS2 disc image (*.iso)\0*.iso\0All files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = static_cast<DWORD>(std::size(file));
    ofn.lpstrInitialDir = initialDir.empty() ? nullptr : initialDir.c_str();
    ofn.lpstrTitle = L"Choose your Mark of Kri disc image";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (!GetOpenFileNameW(&ofn))
        return {};
    return fs::path(file);
}
} // namespace mokl
