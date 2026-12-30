#pragma once
// The few numbers of the Vulkan API that query.cpp needs, so that it builds without the Vulkan headers.
// vk_layout_check.cpp compares every one of them with the official headers.
#include <cstddef>
#include <cstdint>

namespace vkmin
{
    using Handle = struct Opaque_ *;
    using Proc = void(__stdcall *)();
    using GetInstanceProcAddr = Proc(__stdcall *)(Handle, const char *);

    enum : uint32_t
    {
        kApplicationInfo = 0, kInstanceCreateInfo = 1, kDeviceQueueCreateInfo = 2, kDeviceCreateInfo = 3,
        kVulkan11Properties = 50, kVulkan12Features = 51, kVulkan13Features = 53,
        kFeatures2 = 1000059000, kProperties2 = 1000059001,
        kAccelerationFeatures = 1000150013, kRayQueryFeatures = 1000348013,
    };

    struct ApplicationInfo { uint32_t sType; const void *pNext; const char *app; uint32_t appVersion; const char *engine; uint32_t engineVersion, api; };
    struct InstanceCreateInfo { uint32_t sType; const void *pNext; uint32_t flags; const ApplicationInfo *app; uint32_t layerCount; const char *const *layers; uint32_t extCount; const char *const *exts; };
    struct QueueCreateInfo { uint32_t sType; const void *pNext; uint32_t flags, family, count; const float *priorities; };
    struct DeviceCreateInfo { uint32_t sType; const void *pNext; uint32_t flags, queueInfoCount; const QueueCreateInfo *queueInfos; uint32_t layerCount; const char *const *layers; uint32_t extCount; const char *const *exts; const void *features; };
    struct Extension { char name[256]; uint32_t version; };
    struct QueueFamily { uint32_t flags, count, timestampBits, granularity[3]; }; // flags: 1 graphics, 2 compute
    struct Memory { uint32_t typeCount; struct { uint32_t flags, heap; } types[32]; uint32_t heapCount; struct { uint64_t size; uint32_t flags; } heaps[16]; };

    // Larger structures are read as bytes behind sType and pNext.
    struct alignas(8) Block
    {
        uint32_t sType; void *pNext;
        uint8_t data[2032];
        uint32_t u32(size_t offsetInStruct) const { return *reinterpret_cast<const uint32_t *>(reinterpret_cast<const uint8_t *>(this) + offsetInStruct); }
        uint64_t u64(size_t offsetInStruct) const { return uint64_t{u32(offsetInStruct)} | uint64_t{u32(offsetInStruct + 4)} << 32; }
        void set(size_t offsetInStruct) { *reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>(this) + offsetInStruct) = 1u; }
    };

    // Offsets in VkPhysicalDeviceProperties2 (16 bytes before VkPhysicalDeviceProperties; its limits begin at 296).
    constexpr size_t kApi = 16, kDriver = 20, kVendor = 24, kDevice = 28, kType = 32, kName = 36, kLimits = 16 + 296;
    constexpr size_t kStorageRange = kLimits + 28, kSharedMemory = kLimits + 216, kInvocations = kLimits + 232, kGroupSize = kLimits + 236;
    // VkPhysicalDeviceFeatures2
    constexpr size_t kExtendedFormats = 16 + 116, kReadWithoutFormat = 16 + 124, kWriteWithoutFormat = 16 + 128, kFloat64 = 16 + 156, kInt64 = 16 + 160;
    constexpr size_t kTimeline = 164, kBufferAddress = 168;  // VkPhysicalDeviceVulkan12Features
    constexpr size_t kSync2 = 52, kDynamicRendering = 64;    // VkPhysicalDeviceVulkan13Features
    constexpr size_t kLuid = 48, kLuidValid = 60, kSubgroupOps = 72; // VkPhysicalDeviceVulkan11Properties
    constexpr size_t kFirstFlag = 16;                        // rayQuery, accelerationStructure
    constexpr uint32_t kSubgroups = 1u | 4u | 128u;          // basic, arithmetic, quad
}
