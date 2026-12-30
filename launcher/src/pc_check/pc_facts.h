#pragma once
// What the PC check found out. Plain data: filled by query.cpp on a real PC, or by hand in tests/pc_check_decide.cpp.
#include <cstdint>
#include <string>
#include <vector>

namespace mokpc_check
{
    enum class Probe { NotRun, Ok, Missing, Failed, Crashed, TimedOut }; // Missing: the Windows or driver DLL is not there

    struct Adapter // one graphics adapter as DXGI lists it
    {
        std::string name;
        uint32_t vendor = 0, device = 0;
        uint64_t luid = 0; // changes at every start of Windows; only to match lists, never printed
        uint64_t dedicatedBytes = 0, sharedBytes = 0;
        std::string driver;
        bool software = false;

        bool d3d11Tried = false, d3d11Device = false;
        uint32_t d3d11Level = 0;  // D3D_FEATURE_LEVEL, 0xb000 = 11_0
        bool doubles = false, extendedDoubles = false;

        bool d3d12Tried = false, d3d12Device = false;
        uint32_t d3d12Level = 0;  // 0xc200 = 12_2
        uint32_t shaderModel = 0; // 0x66 = 6.6
        bool d3d12Doubles = false, d3d12Int64 = false;
    };

    struct VulkanGpu
    {
        std::string name;
        uint32_t vendor = 0, device = 0, api = 0, driver = 0;
        uint32_t type = 0; // VkPhysicalDeviceType: 1 integrated, 2 discrete, 3 virtual, 4 CPU
        uint64_t luid = 0, localBytes = 0;
        bool float64 = false, int64 = false, sync2 = false, dynamicRendering = false, timeline = false;
        uint32_t invocations = 0, groupX = 0, groupY = 0, sharedMemory = 0, storageRange = 0;
        bool pushDescriptor = false, swapchain = false, presents = false;
        uint32_t graphicsQueues = 0; // in the first family with graphics and compute; 0 = no such family
        uint32_t computeQueues = 0;  // in the first compute-only family with timestamps
        bool frameGeneration = false; // image formats and subgroup operations FSR needs
        bool rayExtensions = false, rayFeatures = false;
        bool deviceTried = false, deviceMade = false; // a device with the game's features and queues
    };

    struct Facts
    {
        uint32_t winMajor = 0, winMinor = 0, winBuild = 0;
        bool arm64 = false, remoteSession = false, hypervisorGuest = false;
        uint32_t processors = 0;
        uint64_t memoryBytes = 0;

        Probe dxgi = Probe::NotRun, d3d11 = Probe::NotRun, d3d12 = Probe::NotRun, vulkan = Probe::NotRun;
        std::vector<Adapter> adapters;

        uint32_t vulkanLoader = 0; // version, 0 = none
        bool vulkanInstance = false, vulkanSurface = false;
        std::vector<VulkanGpu> gpus;
    };
}
