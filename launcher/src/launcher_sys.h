// Mark of Kri launcher: Windows-specific helpers (processes, GPU probes, file dialog).
#pragma once

#include <atomic>
#include <memory>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace mokl
{
namespace fs = std::filesystem;

fs::path exeDirectory();

// Vulkan availability (loads vulkan-1.dll at run time; no SDK needed).
struct VulkanProbe
{
    bool available = false;
    std::string deviceName; // best device
    std::string reason;     // why not available (empty when available)
    std::string rayTracingReason; // why ray queries are not available on that device (empty when they are)
    std::string frameGenerationReason; // the same for frame generation; only from MokPcCheck.exe (launcher_renderers.cpp)
};
VulkanProbe probeVulkan();

// Primary DXGI adapter identity (vendor/device/driver version), used in the shader stamp.
std::string gpuIdentity(std::string *displayName = nullptr);
// Windows HDR state of any connected monitor: 1 on, 0 off, -1 unknown.
int windowsHdrState();

// Child process with stdout+stderr captured into a string (or a log file), run on its own thread.
class ChildProcess
{
public:
    // env: extra NAME=VALUE entries added to the launcher's environment.
    // logFile: when not empty, output goes to that file instead of being captured.
    // The child keeps running if the ChildProcess (or the launcher) goes away.
    bool start(const std::wstring &commandLine, const fs::path &workDir,
               const std::vector<std::pair<std::wstring, std::wstring>> &env, const fs::path &logFile,
               std::string &error);
    bool started() const { return m_state != nullptr; }
    bool running() const;
    bool finished() const { return started() && !running(); }
    unsigned long exitCode() const;
    std::string output() const;
    void kill();
    bool wait(unsigned timeoutMs); // true if it ended within the time

private:
    struct State;
    std::shared_ptr<State> m_state;
};

// Open-file dialog for disc images. Returns an empty path when cancelled.
fs::path browseForIso(void *ownerHwnd, const fs::path &current);
} // namespace mokl
